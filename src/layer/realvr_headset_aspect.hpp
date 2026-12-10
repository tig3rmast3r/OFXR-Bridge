#pragma once

#include "xrfg/luke_dispatch_module.hpp"
#include "xrfg/realvr_aspect_scope.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <numeric>
#include <vector>

namespace xrfg::realvr_aspect {

enum class PresetResult { applied, already_applied, wrong_image, write_failed, protection_failed, module_unavailable };

inline const IMAGE_NT_HEADERS64* realvr_image_headers(HMODULE module) noexcept {
    const auto base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!module || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_lfanew > 4096 - static_cast<LONG>(sizeof(IMAGE_NT_HEADERS64))) {
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC || !GetProcAddress(module, "RealVRVersion")) {
        return nullptr;
    }
    return nt;
}

inline std::uint64_t file_version(HMODULE module) noexcept {
    try {
        if (!module) return 0;
        wchar_t path[32768]{};
        const auto length = GetModuleFileNameW(module, path, ARRAYSIZE(path));
        if (!length || length == ARRAYSIZE(path)) return 0;
        DWORD unused{};
        const auto bytes = GetFileVersionInfoSizeW(path, &unused);
        if (!bytes) return 0;
        std::vector<unsigned char> version(bytes);
        if (!GetFileVersionInfoW(path, 0, bytes, version.data())) return 0;
        VS_FIXEDFILEINFO* info{};
        UINT info_bytes{};
        if (!VerQueryValueW(version.data(), L"\\", reinterpret_cast<void**>(&info), &info_bytes) ||
            !info || info_bytes < sizeof(*info) || info->dwSignature != 0xfeef04bd) return 0;
        return (std::uint64_t{info->dwFileVersionMS} << 32) | info->dwFileVersionLS;
    } catch (...) { return 0; }
}

inline bool compatible_image(HMODULE module) noexcept {
    const auto* nt = realvr_image_headers(module);
    return nt && nt->FileHeader.TimeDateStamp == 0x6b08c074 &&
        nt->OptionalHeader.SizeOfImage == 0x691f000;
}

inline bool protected_image_range(HMODULE module, const void* address, std::size_t size,
    DWORD protection = PAGE_READONLY) noexcept {
    MEMORY_BASIC_INFORMATION region{};
    return VirtualQuery(address, &region, sizeof(region)) == sizeof(region) &&
        region.AllocationBase == module && region.Type == MEM_IMAGE &&
        region.State == MEM_COMMIT && region.Protect == protection &&
        reinterpret_cast<std::uintptr_t>(address) + size <=
            reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
}

inline PresetResult replace_preset(HMODULE module, std::uint32_t width, std::uint32_t height) noexcept {
    struct PresetLayout {
        DWORD timestamp;
        DWORD image_size;
        std::uint32_t table_rva;
        std::uint32_t menu_rva;
        std::uint32_t resize_rva;
        std::array<unsigned char, 7> menu_reference;
        std::array<unsigned char, 7> resize_reference;
    };
    constexpr std::array layouts{
        // R.E.A.L. 2611.27.2.5768
        PresetLayout{0x6b08c074, 0x691f000, 0x599cc0, 0x2cf5f9, 0x2cfe82,
            {0x4c, 0x8d, 0x35, 0xc0, 0xa6, 0x2c, 0x00},
            {0x48, 0x8d, 0x15, 0x37, 0x9e, 0x2c, 0x00}},
    };
    static_assert(std::all_of(layouts.begin(), layouts.end(), [](const auto& layout) {
        return layout.table_rva % alignof(LONG64) == 0;
    }));
    constexpr std::uint32_t stock_aspects[] = {1, 1, 5, 4, 4, 3, 3, 2, 16, 10, 16, 9};
    constexpr LONG64 square = (LONG64{1} << 32) | 1;
    if (!width || !height) return PresetResult::wrong_image;
    const auto divisor = std::gcd(width, height);
    const auto numerator = width / divisor;
    const auto denominator = height / divisor;
    if (numerator > INT32_MAX || denominator > INT32_MAX) return PresetResult::wrong_image;
    const LONG64 aspect = (static_cast<LONG64>(denominator) << 32) | numerator;

    const auto base = reinterpret_cast<unsigned char*>(module);
    const auto* nt = realvr_image_headers(module);
    if (!nt) return PresetResult::wrong_image;

    const auto layout = std::find_if(layouts.begin(), layouts.end(), [nt](const auto& candidate) {
        return candidate.timestamp == nt->FileHeader.TimeDateStamp &&
               candidate.image_size == nt->OptionalHeader.SizeOfImage;
    });
    if (layout == layouts.end() ||
        std::memcmp(base + layout->menu_rva, layout->menu_reference.data(), layout->menu_reference.size()) != 0 ||
        std::memcmp(base + layout->resize_rva, layout->resize_reference.data(), layout->resize_reference.size()) != 0) {
        return PresetResult::wrong_image;
    }

    auto* table = base + layout->table_rva;
    if (!protected_image_range(module, table, sizeof(stock_aspects))) {
        return PresetResult::wrong_image;
    }

    LONG64 first{};
    std::memcpy(&first, table, sizeof(first));
    if (std::memcmp(table + sizeof(first), stock_aspects + 2,
            sizeof(stock_aspects) - sizeof(first)) != 0) {
        return PresetResult::wrong_image;
    }
    if (first == aspect) return PresetResult::already_applied;
    if (first != square) return PresetResult::wrong_image;

    DWORD protection{};
    if (!VirtualProtect(table, sizeof(first), PAGE_WRITECOPY, &protection)) {
        return PresetResult::write_failed;
    }
    const LONG64 prior = InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64*>(table), aspect, square);
    DWORD temporary_protection{};
    if (!VirtualProtect(table, sizeof(first), protection, &temporary_protection)) {
        return PresetResult::protection_failed;
    }
    if (prior == square) return PresetResult::applied;
    return prior == aspect ? PresetResult::already_applied : PresetResult::wrong_image;
}

#if defined(_WIN64)
// The title can use its callback between OpenXR instances. Keep the callback
// resident and modify only the process-private copy of the validated slot.
inline PresetResult install_image_callback(
    void* address, void* original, void* callback) noexcept {
    HMODULE retained{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(callback), &retained)) {
        return PresetResult::write_failed;
    }
    auto* slot = static_cast<void* volatile*>(address);
    DWORD protection{};
    if (!VirtualProtect(address, sizeof(*slot), PAGE_WRITECOPY, &protection)) {
        return PresetResult::write_failed;
    }
    const auto previous = InterlockedCompareExchangePointer(slot, callback, original);
    DWORD temporary_protection{};
    if (!VirtualProtect(address, sizeof(*slot), protection, &temporary_protection)) {
        if (previous == original) {
            InterlockedCompareExchangePointer(slot, original, callback);
            static_cast<void>(VirtualProtect(address, sizeof(*slot), protection, &temporary_protection));
        }
        return PresetResult::protection_failed;
    }
    return previous == original ? PresetResult::applied : PresetResult::wrong_image;
}

namespace display_modes {

struct DisplayMode {
    std::uint32_t width, height;
    bool operator==(const DisplayMode&) const = default;
};
static_assert(sizeof(DisplayMode) == 8);
using ModeProvider = std::uint32_t (*)(const void*, std::uint32_t, DisplayMode*) noexcept;
constexpr std::uint32_t stock_mode_count = 14;
inline std::atomic<ModeProvider> original_provider{};
inline std::atomic<std::uint64_t> requested_mode{};

inline std::uint32_t enumerate_with_headset_mode(
    const void* manager, std::uint32_t index, DisplayMode* mode) noexcept {
    const auto original = original_provider.load(std::memory_order_acquire);
    const auto packed = requested_mode.load(std::memory_order_acquire);
    const DisplayMode headset{static_cast<std::uint32_t>(packed >> 32), static_cast<std::uint32_t>(packed)};
    DisplayMode scratch{};
    if (!original) return 0;
    const auto count = original(manager, index, mode ? mode : &scratch);
    if (!packed || count != stock_mode_count) return count;

    for (std::uint32_t base_index = 0; base_index < count; ++base_index) {
        original(manager, base_index, &scratch);
        if (scratch == headset) return count;
    }
    if (index == count && mode) *mode = headset;
    return count + 1;
}

// R.E.A.L. 2611.27.2.5768. KCD2 uses this provider for DXGI
// GetDisplayModeList/GetDisplayModeList1 and Win32 EnumDisplaySettings.
inline PresetResult add_display_mode(HMODULE module, std::uint32_t width, std::uint32_t height) noexcept {
    constexpr std::uint32_t slot_rva = 0x5cd470;
    constexpr std::uint32_t type_name_rva = 0x7ab548;
    constexpr char type_name[] = ".?AVKCD2Mgr@@";
    constexpr std::uint32_t provider_rva = 0x234240;
    constexpr unsigned char provider_prologue[] = {
        0x40, 0x57, 0x48, 0x83, 0xec, 0x20, 0x44, 0x8b, 0x89, 0xf0, 0x01, 0x00, 0x00,
        0xb8, 0x06, 0x00, 0x00, 0x00, 0x44, 0x3b, 0xc8, 0x49, 0x8b, 0xf8,
        0x44, 0x0f, 0x47, 0xc8, 0x83, 0xfa, 0x02, 0x73,
    };
    static_assert(slot_rva % alignof(void*) == 0);
    const auto base = reinterpret_cast<unsigned char*>(module);
    if (!width || !height || width > INT32_MAX || height > INT32_MAX || !compatible_image(module) ||
        std::memcmp(base + type_name_rva, type_name, sizeof(type_name)) != 0 ||
        std::memcmp(base + provider_rva, provider_prologue, sizeof(provider_prologue)) != 0) {
        return PresetResult::wrong_image;
    }

    auto* slot = reinterpret_cast<void* volatile*>(base + slot_rva);
    auto* expected_address = static_cast<void*>(base + provider_rva);
    auto* callback_address = reinterpret_cast<void*>(&enumerate_with_headset_mode);
    const auto expected_provider = reinterpret_cast<ModeProvider>(expected_address);
    const auto published_provider = original_provider.load(std::memory_order_acquire);
    if (!protected_image_range(module, base + slot_rva, sizeof(*slot)) ||
        (published_provider && published_provider != expected_provider)) {
        return PresetResult::wrong_image;
    }
    const auto current = *slot;
    const auto packed = (std::uint64_t{width} << 32) | height;
    if (current == callback_address && published_provider == expected_provider) {
        requested_mode.store(packed, std::memory_order_release);
        return PresetResult::already_applied;
    }
    if (current != expected_address) return PresetResult::wrong_image;

    original_provider.store(expected_provider, std::memory_order_release);
    requested_mode.store(packed, std::memory_order_release);
    return install_image_callback(base + slot_rva, expected_address, callback_address);
}

} // namespace display_modes

namespace spiderman {

using ResizeAspectQuery = bool (*)(const void*, std::uint64_t*, float*) noexcept;
inline std::atomic<ResizeAspectQuery> original_query{};
inline std::atomic<float> headset_aspect{1.0f};

inline bool query_headset_aspect(
    const void* runtime, std::uint64_t* source_size, float* aspect) noexcept {
    const auto original = original_query.load(std::memory_order_acquire);
    const bool available = original(runtime, source_size, aspect);
    if (available && *aspect == 1.0f) {
        *aspect = headset_aspect.load(std::memory_order_acquire);
    }
    return available;
}

inline PresetResult update_camera_projection(HMODULE module, bool install) noexcept {
    // R.E.A.L. 2611.27.2.5768 converts a tangent to an angle only near a square.
    // Spider-Man expects a horizontal angle with its aspect clamped to 16:9.
    // Keep the original zero-height fallback, arctangent and VR-only checks.
    constexpr std::uint32_t projection_rva = 0x24dbd0;
    constexpr std::uint32_t aspect_limit_rva = 0x629f7c;
    constexpr auto aspect_limit = std::bit_cast<std::uint32_t>(16.0f / 9.0f);
    constexpr unsigned char dimensions[] = {
        0x8b, 0x4f, 0x10, 0x85, 0xc9, 0x74, 0x3e, 0x8b, 0x47, 0x0c, 0x0f, 0x57, 0xc9,
        0x0f, 0x57, 0xc0, 0xf3, 0x48, 0x0f, 0x2a, 0xc1, 0xf3, 0x48, 0x0f, 0x2a, 0xc8,
        0xf3, 0x0f, 0x5e, 0xc8, 0xf3,
    };
    constexpr std::array<unsigned char, 16> stock{
        0x41, 0x0f, 0x5c, 0xcf, 0x0f, 0x5a, 0xc1, 0x0f,
        0x54, 0x05, 0x82, 0xd2, 0x3d, 0x00, 0x66, 0x0f,
    };
    constexpr std::array<unsigned char, 16> corrected{
        0x0f, 0x5d, 0x0d, 0xa5, 0xc3, 0x3d, 0x00, // minss xmm1, [aspect_limit], with the preceding F3
        0xc5, 0xf2, 0x59, 0x45, 0xe0,             // vmulss xmm0, xmm1, [rbp-20h]
        0xeb, 0x1d, 0x90, 0x90,                   // Continue at the original atan call.
    };
    constexpr unsigned char conversion[] = {
        0x5a, 0xc8, 0xf3, 0x0f, 0x10, 0x05, 0x72, 0xc1, 0x3d, 0x00, 0x0f, 0x2f, 0xc1,
        0x73, 0x07, 0xf3, 0x0f, 0x10, 0x45, 0xe0, 0xeb, 0x0a, 0xf3, 0x0f, 0x10, 0x45,
        0xe0, 0xe8, 0x30, 0x5e, 0x27, 0x00,
    };
    static_assert(projection_rva % 16 == 0);
    const auto base = reinterpret_cast<unsigned char*>(module);
    auto* code = base + projection_rva;
    if (!IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE) ||
        !IsProcessorFeaturePresent(PF_COMPARE_EXCHANGE128)) {
        OutputDebugStringW(L"OFXR headset aspect: Spider-Man projection requires AVX and 128-bit compare exchange.\n");
        return PresetResult::wrong_image;
    }
    if (!protected_image_range(module, code - sizeof(dimensions),
            sizeof(dimensions) + stock.size() + sizeof(conversion), PAGE_EXECUTE_READ) ||
        std::memcmp(code - sizeof(dimensions), dimensions, sizeof(dimensions)) != 0 ||
        std::memcmp(code + stock.size(), conversion, sizeof(conversion)) != 0 ||
        std::memcmp(base + aspect_limit_rva, &aspect_limit, sizeof(aspect_limit)) != 0) {
        return PresetResult::wrong_image;
    }
    const auto& from = install ? stock : corrected;
    const auto& to = install ? corrected : stock;
    if (std::memcmp(code, to.data(), to.size()) == 0) return PresetResult::already_applied;
    if (std::memcmp(code, from.data(), from.size()) != 0) return PresetResult::wrong_image;

    DWORD protection{};
    if (!VirtualProtect(code, from.size(), PAGE_EXECUTE_WRITECOPY, &protection)) {
        return PresetResult::write_failed;
    }
    auto* destination = reinterpret_cast<volatile LONG64*>(code);
    alignas(16) auto expected = std::bit_cast<std::array<LONG64, 2>>(from);
    const auto replacement = std::bit_cast<std::array<LONG64, 2>>(to);
    const bool exchanged =
        InterlockedCompareExchange128(destination, replacement[1], replacement[0], expected.data()) != 0;
    const auto rollback = [&] {
        alignas(16) auto current = replacement;
        InterlockedCompareExchange128(destination, expected[1], expected[0], current.data());
        static_cast<void>(FlushInstructionCache(GetCurrentProcess(), code, from.size()));
    };
    auto result = exchanged ? PresetResult::applied : PresetResult::wrong_image;
    if (exchanged && !FlushInstructionCache(GetCurrentProcess(), code, from.size())) {
        rollback();
        result = PresetResult::write_failed;
    }
    DWORD temporary_protection{};
    if (!VirtualProtect(code, from.size(), protection, &temporary_protection)) {
        if (result == PresetResult::applied) rollback();
        static_cast<void>(VirtualProtect(code, from.size(), protection, &temporary_protection));
        return PresetResult::protection_failed;
    }
    return result;
}

// R.E.A.L. 2611.27.2.5768: runtime_SPIDEY supplies a literal 1.0 aspect to
// both startup and interactive resizing, which bypasses the ratio presets.
inline PresetResult override_resize_aspect(
    HMODULE module, std::uint32_t width, std::uint32_t height) noexcept {
    constexpr std::uint32_t slot_rva = 0x5ac6f0;
    constexpr std::uint32_t query_rva = 0x250500;
    constexpr std::uint32_t type_name_rva = 0x7a1450;
    constexpr char type_name[] = ".?AVruntime_SPIDEY@@";
    constexpr unsigned char stock_query[] = {
        0x48, 0x8b, 0x81, 0x88, 0x12, 0x84, 0x00, // Return the existing source size.
        0x48, 0x89, 0x02, 0xb0, 0x01,
        0x41, 0xc7, 0x00, 0x00, 0x00, 0x80, 0x3f, 0xc3, // Fixed 1.0 aspect.
    };
    static_assert(slot_rva % alignof(void*) == 0);
    const auto* nt = realvr_image_headers(module);
    const auto base = reinterpret_cast<unsigned char*>(module);
    if (!width || !height || !nt ||
        nt->FileHeader.TimeDateStamp != 0x6b08c074 || nt->OptionalHeader.SizeOfImage != 0x691f000 ||
        std::memcmp(base + type_name_rva, type_name, sizeof(type_name)) != 0 ||
        std::memcmp(base + query_rva, stock_query, sizeof(stock_query)) != 0) {
        return PresetResult::wrong_image;
    }

    auto* slot = reinterpret_cast<void* volatile*>(base + slot_rva);
    auto* expected_address = static_cast<void*>(base + query_rva);
    auto* callback_address = reinterpret_cast<void*>(&query_headset_aspect);
    const auto expected_query = reinterpret_cast<ResizeAspectQuery>(expected_address);
    const auto published_query = original_query.load(std::memory_order_acquire);
    if (!protected_image_range(module, base + slot_rva, sizeof(*slot)) ||
        (published_query && published_query != expected_query)) {
        return PresetResult::wrong_image;
    }
    const auto current = *slot;
    if (current != expected_address &&
        (current != callback_address || published_query != expected_query)) {
        return PresetResult::wrong_image;
    }
    const auto projection = update_camera_projection(module, true);
    if (projection != PresetResult::applied && projection != PresetResult::already_applied) {
        return projection;
    }
    const auto ratio = static_cast<float>(width) / static_cast<float>(height);
    if (current == callback_address) {
        headset_aspect.store(ratio, std::memory_order_release);
        return PresetResult::already_applied;
    }

    original_query.store(expected_query, std::memory_order_release);
    headset_aspect.store(ratio, std::memory_order_release);
    const auto resized = install_image_callback(base + slot_rva, expected_address, callback_address);
    if (resized != PresetResult::applied && projection == PresetResult::applied) {
        const auto restored = update_camera_projection(module, false);
        if (restored != PresetResult::applied && restored != PresetResult::already_applied) {
            return restored;
        }
    }
    return resized;
}

} // namespace spiderman

inline PresetResult apply(AspectTarget target, std::uint32_t width, std::uint32_t height) noexcept {
    const auto loaded = xrfg::luke_dispatch_module();
    HMODULE module{};
    if (!loaded || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(loaded), &module)) {
        OutputDebugStringW(L"OFXR headset aspect: R.E.A.L. module is not loaded.\n");
        return PresetResult::module_unavailable;
    }
    if (!compatible_image(module) || file_version(module) != supported_file_version) {
        FreeLibrary(module);
        return PresetResult::wrong_image;
    }
    // Serialize instance creation attempts that could touch the same page.
    static SRWLOCK preset_lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&preset_lock);
    auto result = PresetResult::wrong_image;
    switch (target) {
        case AspectTarget::kcd2_mode_list:
            result = display_modes::add_display_mode(module, width, height);
            break;
        case AspectTarget::spiderman_resize:
            result = spiderman::override_resize_aspect(module, width, height);
            break;
        case AspectTarget::ratio_preset:
            result = replace_preset(module, width, height);
            break;
        case AspectTarget::unsupported:
        case AspectTarget::manual_config:
        case AspectTarget::native_match:
            break;
    }
    ReleaseSRWLockExclusive(&preset_lock);
    FreeLibrary(module);
    switch (result) {
        case PresetResult::applied:
        case PresetResult::already_applied:
            if (target == AspectTarget::kcd2_mode_list) {
                OutputDebugStringW(L"OFXR headset aspect: added headset video mode.\n");
            } else if (target == AspectTarget::spiderman_resize) {
                OutputDebugStringW(L"OFXR headset aspect: updated Spider-Man Remastered resize and camera projection.\n");
            } else {
                OutputDebugStringW(L"OFXR headset aspect: updated R.E.A.L. preset.\n");
            }
            break;
        case PresetResult::wrong_image:
            OutputDebugStringW(L"OFXR headset aspect: unexpected R.E.A.L. build or mode data.\n");
            break;
        case PresetResult::write_failed:
            OutputDebugStringW(L"OFXR headset aspect: could not obtain a private writable page.\n");
            break;
        case PresetResult::protection_failed:
            OutputDebugStringW(L"OFXR headset aspect: could not restore the original page protection.\n");
            break;
        case PresetResult::module_unavailable:
            break;
    }
    return result;
}
#endif

} // namespace xrfg::realvr_aspect

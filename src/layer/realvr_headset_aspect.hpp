#pragma once

#include "xrfg/realvr_aspect_scope.hpp"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <numeric>

namespace xrfg::realvr_aspect {

enum class PresetResult { applied, already_applied, wrong_image, write_failed, protection_failed };

// These addresses and data describe R.E.A.L. 2611.5.2.5692.
inline PresetResult replace_preset(HMODULE module, std::uint32_t width, std::uint32_t height) noexcept {
    constexpr std::uint32_t table_rva = 0x598c90;
    constexpr std::uint32_t menu_rva = 0x2cec39;
    constexpr std::uint32_t apply_rva = 0x2cf4c2;
    constexpr unsigned char menu_reference[] = {0x4c, 0x8d, 0x35, 0x50, 0xa0, 0x2c, 0x00};
    constexpr unsigned char apply_reference[] = {0x48, 0x8d, 0x15, 0xc7, 0x97, 0x2c, 0x00};
    constexpr std::uint32_t stock_aspects[] = {1, 1, 5, 4, 4, 3, 3, 2, 16, 10, 16, 9};
    constexpr LONG64 square = (LONG64{1} << 32) | 1;
    if (!width || !height) return PresetResult::wrong_image;
    const auto divisor = std::gcd(width, height);
    const auto numerator = width / divisor;
    const auto denominator = height / divisor;
    if (numerator > INT32_MAX || denominator > INT32_MAX) return PresetResult::wrong_image;
    const LONG64 aspect = (static_cast<LONG64>(denominator) << 32) | numerator;
    static_assert(table_rva % alignof(LONG64) == 0);

    const auto base = reinterpret_cast<unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!module || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_lfanew > 4096 - static_cast<LONG>(sizeof(IMAGE_NT_HEADERS64))) {
        return PresetResult::wrong_image;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.TimeDateStamp != 0x6aece162 || nt->OptionalHeader.SizeOfImage != 0x691d000 ||
        !GetProcAddress(module, "RealVRVersion") ||
        std::memcmp(base + menu_rva, menu_reference, sizeof(menu_reference)) != 0 ||
        std::memcmp(base + apply_rva, apply_reference, sizeof(apply_reference)) != 0) {
        return PresetResult::wrong_image;
    }

    auto* table = base + table_rva;
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(table, &region, sizeof(region)) != sizeof(region) ||
        region.AllocationBase != base || region.Type != MEM_IMAGE ||
        region.State != MEM_COMMIT || region.Protect != PAGE_READONLY ||
        reinterpret_cast<std::uintptr_t>(table + sizeof(stock_aspects)) >
            reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize) {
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

inline bool supported_process() noexcept {
    wchar_t executable[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    if (length == 0 || length == ARRAYSIZE(executable)) return false;
    const auto* separator = std::wcsrchr(executable, L'\\');
    return supported_executable(separator ? separator + 1 : executable);
}

inline void apply(std::uint32_t width, std::uint32_t height) noexcept {
    HMODULE module{};
    if (!GetModuleHandleExW(0, L"RealVR64.dll", &module)) {
        OutputDebugStringW(L"OFXR Doom resolution trial: RealVR64.dll is not loaded.\n");
        return;
    }
    // Serialize instance creation attempts that could touch the same page.
    static SRWLOCK preset_lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&preset_lock);
    const auto result = replace_preset(module, width, height);
    ReleaseSRWLockExclusive(&preset_lock);
    FreeLibrary(module);
    switch (result) {
        case PresetResult::applied:
        case PresetResult::already_applied:
            OutputDebugStringW(L"OFXR headset aspect: updated R.E.A.L. preset.\n");
            break;
        case PresetResult::wrong_image:
            OutputDebugStringW(L"OFXR Doom resolution trial: unexpected R.E.A.L. build or preset data.\n");
            break;
        case PresetResult::write_failed:
            OutputDebugStringW(L"OFXR Doom resolution trial: could not obtain a private writable page.\n");
            break;
        case PresetResult::protection_failed:
            OutputDebugStringW(L"OFXR Doom resolution trial: could not restore the original page protection.\n");
            break;
    }
}

} // namespace xrfg::realvr_aspect

#include "xrfg/d3d11_dlss_guides.hpp"
#include "xrfg/d3d11_d3d12_interop.hpp"
#include <mutex>
#include <unordered_map>
#include <atomic>
#include <vector>
#include <algorithm>

namespace xrfg {
class D3D11GuideCaptureOwner {
public:
    bool registered{};
    ~D3D11GuideCaptureOwner() {
        if(registered)unregister_d3d11_guide_owner(reinterpret_cast<std::uintptr_t>(this));
    }
};
namespace {
using Microsoft::WRL::ComPtr;
constexpr GUID receipt_guid{0x62935ac7, 0x5aac, 0x47d9, {0xaa,0x59,0x97,0x61,0x46,0x3f,0x96,0x28}};
constexpr GUID sr_origin_guid{0x8fdb3301, 0x6ed0, 0x45ab, {0x80,0x7a,0x3b,0x31,0xe9,0x6d,0x22,0x78}};
constexpr GUID sr_staging_guid{0x0b8a3333, 0x5c67, 0x4f71, {0x89,0xcd,0xd8,0x4e,0x32,0x46,0xa2,0x0c}};
constexpr GUID d3d11_device_owner_guid{0x4a7b2e91, 0x91c4, 0x4d3f, {0x9a,0x12,0x6e,0x53,0xc0,0x21,0x8d,0x74}};
struct SrDestination { std::uintptr_t session{}; std::vector<ComPtr<ID3D11Texture2D>> images; };
struct SrStagingTarget {
    ComPtr<ID3D11Resource> image;
    std::uint64_t source_token{};
    std::uintptr_t swapchain{};
    bool ambiguous{};
};
struct Owner { ComPtr<IUnknown> identity; ComPtr<ID3D11Device> source; ComPtr<ID3D12Device> device; ComPtr<ID3D12CommandQueue> queue; std::uint64_t generation{}; bool claimed{}; std::weak_ptr<D3D11GuideCaptureOwner> capture; bool capture_owned{},luke_camera{}; };
struct OwnerRegistry {
    std::mutex mutex;
    std::unordered_map<std::uintptr_t,Owner> values;
    std::unordered_map<std::uintptr_t,SrDestination> sr_destinations;
    std::unordered_map<std::uint64_t,std::weak_ptr<D3D11SuperResolutionFrame>> sr_frames;
    std::unordered_map<IUnknown*,SrStagingTarget> sr_staging;
    std::uint64_t generation{1}, sr_frame{1}, sr_staging_token{1};
    std::atomic<bool> sr_pending{};
};
// Late SessionState destructors may still unregister after static containers
// start tearing down. Session erasure releases all retained COM owners.
auto* const owner_registry=new OwnerRegistry;
auto& owner_mutex=owner_registry->mutex;
auto& owners=owner_registry->values;
auto& next_generation=owner_registry->generation;
ComPtr<IUnknown> identity(IUnknown* object) {
    ComPtr<IUnknown> result;
    if (object) object->QueryInterface(IID_PPV_ARGS(result.GetAddressOf()));
    return result;
}
bool shape(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& description) {
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf())))) return false;
    texture->GetDesc(&description);
    return description.ArraySize == 1 && description.MipLevels == 1 && description.SampleDesc.Count == 1;
}
std::uintptr_t sr_swapchain_locked(IUnknown* key) {
    std::uintptr_t found{};
    if (!key) return 0;
    for (const auto& [swapchain,entry]:owner_registry->sr_destinations)
        for (const auto& image:entry.images) if (identity(image.Get()).Get()==key) {
            if (found && found!=swapchain) return 0;
            found=swapchain;
        }
    return found;
}
DXGI_FORMAT sr_copy_format_family(DXGI_FORMAT format) {
    if (format>=DXGI_FORMAT_R32G32B32A32_TYPELESS && format<=DXGI_FORMAT_R32G32B32A32_SINT) return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    if (format>=DXGI_FORMAT_R16G16B16A16_TYPELESS && format<=DXGI_FORMAT_R16G16B16A16_SINT) return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    if (format>=DXGI_FORMAT_R10G10B10A2_TYPELESS && format<=DXGI_FORMAT_R10G10B10A2_UINT) return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (format>=DXGI_FORMAT_R8G8B8A8_TYPELESS && format<=DXGI_FORMAT_R8G8B8A8_SINT) return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:case DXGI_FORMAT_B8G8R8A8_TYPELESS:case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_UNORM:case DXGI_FORMAT_B8G8R8X8_TYPELESS:case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    default:return format;
    }
}
HRESULT find_owner_session(ID3D11Device* source, IUnknown* key, std::uintptr_t* matched_session) {
    if (!source || !key || !matched_session) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    *matched_session = 0;
    std::uintptr_t found_session{};
    unsigned matches{};
    std::vector<std::pair<std::uintptr_t, ComPtr<ID3D11Device>>> candidates;
    {
        std::scoped_lock lock(owner_mutex);
        candidates.reserve(owners.size());
        for (const auto& [session, owner] : owners) {
            if (owner.identity.Get() == key) {
                if (++matches > 1) return E_UNEXPECTED;
                found_session = session;
            } else if (owner.source) {
                candidates.emplace_back(session, owner.source);
            }
        }
    }
    for (const auto& [session, candidate] : candidates) {
        if (same_d3d11_device(candidate.Get(), source)) {
            if (++matches > 1) return E_UNEXPECTED;
            found_session = session;
        }
    }
    if (!matches) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    *matched_session = found_session;
    return S_OK;
}
}
bool same_d3d11_device(ID3D11Device* left, ID3D11Device* right) noexcept {
    try {
        if (!left || !right) return false;
        const auto a = identity(left), b = identity(right);
        if (!a || !b) return false;
        if (a.Get() == b.Get()) return true;
        LUID al{}, bl{};
        if (FAILED(d3d11_adapter_luid(left, &al)) || FAILED(d3d11_adapter_luid(right, &bl))) return false;
        if (al.LowPart != bl.LowPart || al.HighPart != bl.HighPart) return false;
        struct Entry { ComPtr<IUnknown> left, right; bool verified{}; };
        struct Cache {
            std::mutex mutex;
            std::array<Entry, 16> entries{};
            std::size_t count{};
        };
        static auto& cache = *new Cache;
        struct Challenge {
            std::uint64_t cache_ptr{}, sequence{}, left_ptr{}, right_ptr{}, phase{};
            bool operator==(const Challenge&) const = default;
        };
        std::scoped_lock lock(cache.mutex);
        for (std::size_t i = 0; i < cache.count; ++i) {
            const auto& entry = cache.entries[i];
            if ((entry.left.Get() == a.Get() && entry.right.Get() == b.Get()) ||
                (entry.left.Get() == b.Get() && entry.right.Get() == a.Get())) {
                return entry.verified;
            }
        }
        if (cache.count == cache.entries.size()) return false;
        auto& entry = cache.entries[cache.count++];
        entry.left = a;
        entry.right = b;
        UINT size{};
        const HRESULT probe_left = left->GetPrivateData(d3d11_device_owner_guid, &size, nullptr);
        size = 0;
        const HRESULT probe_right = right->GetPrivateData(d3d11_device_owner_guid, &size, nullptr);
        bool verified = false;
        if (probe_left == DXGI_ERROR_NOT_FOUND && probe_right == DXGI_ERROR_NOT_FOUND) {
            Challenge sent{reinterpret_cast<std::uintptr_t>(&cache), cache.count,
                reinterpret_cast<std::uintptr_t>(a.Get()),
                reinterpret_cast<std::uintptr_t>(b.Get()), 1};
            Challenge received{};
            bool phase1 = false, phase2 = false;
            if (SUCCEEDED(left->SetPrivateData(d3d11_device_owner_guid, sizeof(sent), &sent))) {
                size = sizeof(received);
                if (SUCCEEDED(right->GetPrivateData(d3d11_device_owner_guid, &size, &received)) &&
                    size == sizeof(sent) && received == sent) {
                    phase1 = true;
                }
            }
            if (phase1) {
                sent.phase = 2;
                received = {};
                if (SUCCEEDED(right->SetPrivateData(d3d11_device_owner_guid, sizeof(sent), &sent))) {
                    size = sizeof(received);
                    if (SUCCEEDED(left->GetPrivateData(d3d11_device_owner_guid, &size, &received)) &&
                        size == sizeof(sent) && received == sent) {
                        phase2 = true;
                    }
                }
            }
            const HRESULT clear_left = left->SetPrivateData(d3d11_device_owner_guid, 0, nullptr);
            const HRESULT clear_right = right->SetPrivateData(d3d11_device_owner_guid, 0, nullptr);
            size = 0;
            const HRESULT verify_left = left->GetPrivateData(d3d11_device_owner_guid, &size, nullptr);
            size = 0;
            const HRESULT verify_right = right->GetPrivateData(d3d11_device_owner_guid, &size, nullptr);
            verified = phase1 && phase2 &&
                (SUCCEEDED(clear_left) || clear_left == DXGI_ERROR_NOT_FOUND) &&
                (SUCCEEDED(clear_right) || clear_right == DXGI_ERROR_NOT_FOUND) &&
                verify_left == DXGI_ERROR_NOT_FOUND && verify_right == DXGI_ERROR_NOT_FOUND;
        }
        entry.verified = verified;
        return verified;
    } catch (...) { return false; }
}
std::uint32_t describe_d3d11_guide_owners(ID3D11Device* source,
    std::uintptr_t* first_owner, std::uint32_t* flags) noexcept {
    if (first_owner) *first_owner = 0;
    if (flags) *flags = 0;
    try {
        std::vector<ComPtr<ID3D11Device>> registered;
        {
            std::scoped_lock lock(owner_mutex);
            registered.reserve(owners.size());
            for (const auto& [session, owner] : owners) {
                static_cast<void>(session);
                if (owner.source) registered.push_back(owner.source);
            }
        }
        if (registered.empty()) return 0;
        if (first_owner) *first_owner = reinterpret_cast<std::uintptr_t>(registered.front().Get());
        if (flags && source) {
            LUID sl{};
            if (SUCCEEDED(d3d11_adapter_luid(source, &sl))) {
                for (const auto& candidate : registered) {
                    LUID cl{};
                    if (SUCCEEDED(d3d11_adapter_luid(candidate.Get(), &cl)) &&
                        cl.LowPart == sl.LowPart && cl.HighPart == sl.HighPart) {
                        *flags |= 1U;
                        break;
                    }
                }
            }
        }
        return static_cast<std::uint32_t>(registered.size());
    } catch (...) { return 0; }
}
void register_d3d11_guide_owner(std::uintptr_t session, ID3D11Device* source, ID3D12Device* device, ID3D12CommandQueue* queue) noexcept {
    try {
        auto key=identity(source); ComPtr<ID3D12Device> queue_device;
        if (!session || !key || !device || !queue || FAILED(queue->GetDevice(IID_PPV_ARGS(queue_device.GetAddressOf()))) ||
            identity(device).Get()!=identity(queue_device.Get()).Get()) return;
        std::scoped_lock lock(owner_mutex);
        if (!next_generation) return;
        owners[session]={key,source,device,queue,next_generation++,false};
    } catch (...) {}
}
void unregister_d3d11_guide_owner(std::uintptr_t session) noexcept {
    try {
        std::scoped_lock lock(owner_mutex); owners.erase(session);
        std::erase_if(owner_registry->sr_staging,[session](const auto& item) {
            const auto entry=owner_registry->sr_destinations.find(item.second.swapchain);
            return entry==owner_registry->sr_destinations.end() || entry->second.session==session;
        });
        std::erase_if(owner_registry->sr_destinations,[session](const auto& item) { return item.second.session==session; });
    } catch (...) {}
}

void register_d3d11_sr_destinations(std::uintptr_t session, std::uint64_t swapchain,
                                   ID3D11Texture2D* const* images, std::size_t count) noexcept {
    try {
        if (!session || !swapchain || !images || !count) return;
        SrDestination entry; entry.session=session;
        for (std::size_t i=0;i<count;++i) {
            D3D11_TEXTURE2D_DESC desc{};
            if (!shape(images[i],desc)) return;
            entry.images.emplace_back(images[i]);
        }
        std::scoped_lock lock(owner_mutex);
        std::erase_if(owner_registry->sr_staging,[swapchain](const auto& item) { return item.second.swapchain==swapchain; });
        owner_registry->sr_destinations[swapchain]=std::move(entry);
    } catch (...) {}
}
void unregister_d3d11_sr_destinations(std::uint64_t swapchain) noexcept {
    try {
        std::scoped_lock lock(owner_mutex);
        std::erase_if(owner_registry->sr_staging,[swapchain](const auto& item) { return item.second.swapchain==swapchain; });
        owner_registry->sr_destinations.erase(swapchain);
    } catch (...) {}
}
bool is_d3d11_sr_destination(ID3D11Resource* resource) noexcept {
    try {
        const auto key=identity(resource); if (!key) return false;
        std::scoped_lock lock(owner_mutex);
        for (const auto& [swapchain,entry]:owner_registry->sr_destinations) {
            static_cast<void>(swapchain);
            for (const auto& image:entry.images) if (identity(image.Get()).Get()==key.Get()) return true;
        }
    } catch (...) {} return false;
}
void observe_d3d11_sr_destination_copy(ID3D11Resource* destination,ID3D11Resource* source) noexcept {
    try {
        D3D11_TEXTURE2D_DESC src{},dst{};
        if (!shape(source,src) || !shape(destination,dst) || src.Width!=dst.Width || src.Height!=dst.Height ||
            sr_copy_format_family(src.Format)!=sr_copy_format_family(dst.Format)) return;
        const auto source_key=identity(source),destination_key=identity(destination);
        if (!source_key || !destination_key || source_key.Get()==destination_key.Get()) return;
        ComPtr<ID3D11Device> source_device,destination_device;
        source->GetDevice(source_device.GetAddressOf());destination->GetDevice(destination_device.GetAddressOf());
        if (!same_d3d11_device(source_device.Get(),destination_device.Get())) return;
        std::scoped_lock lock(owner_mutex);
        const auto swapchain=sr_swapchain_locked(destination_key.Get());if (!swapchain) return;
        auto old=owner_registry->sr_staging.find(source_key.Get());
        std::uint64_t source_token{};UINT token_size=sizeof(source_token);
        if (FAILED(source->GetPrivateData(sr_staging_guid,&token_size,&source_token)) || token_size!=sizeof(source_token)) source_token=0;
        // Never retain application staging textures just for identity: that
        // would keep their VRAM alive after a resize. The resource-local nonce
        // rejects a newly allocated texture reusing an old COM address.
        if (old!=owner_registry->sr_staging.end() && old->second.source_token!=source_token) {
            owner_registry->sr_staging.erase(old);old=owner_registry->sr_staging.end();
        }
        if (old!=owner_registry->sr_staging.end()) {
            if (old->second.swapchain!=swapchain) old->second.ambiguous=true;
            if (!old->second.ambiguous) old->second.image=destination;
            return;
        }
        // Bound CPU metadata and references to already enumerated XR images.
        // XR/session teardown erases all links; unrelated copies never enter.
        if (owner_registry->sr_staging.size()>=64 || !owner_registry->sr_staging_token) return;
        source_token=owner_registry->sr_staging_token++;
        if (FAILED(source->SetPrivateData(sr_staging_guid,sizeof(source_token),&source_token))) return;
        owner_registry->sr_staging.emplace(source_key.Get(),SrStagingTarget{destination,source_token,swapchain,false});
    } catch (...) {}
}
HRESULT resolve_d3d11_sr_destination(ID3D11Resource* color_target,ID3D11Resource** actual_image) noexcept {
    if (!actual_image) return E_POINTER;*actual_image=nullptr;
    try {
        const auto key=identity(color_target);if (!key) return E_INVALIDARG;
        std::scoped_lock lock(owner_mutex);
        if (sr_swapchain_locked(key.Get())) {color_target->AddRef();*actual_image=color_target;return S_OK;}
        const auto found=owner_registry->sr_staging.find(key.Get());
        std::uint64_t source_token{};UINT token_size=sizeof(source_token);
        if (FAILED(color_target->GetPrivateData(sr_staging_guid,&token_size,&source_token)) || token_size!=sizeof(source_token)) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        if (found==owner_registry->sr_staging.end() || found->second.ambiguous ||
            found->second.source_token!=source_token ||
            sr_swapchain_locked(identity(found->second.image.Get()).Get())!=found->second.swapchain) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        return found->second.image.CopyTo(actual_image);
    } catch (...) {return E_FAIL;}
}
bool has_d3d11_sr_destinations(ID3D11Device* device) noexcept {
    try {
        const auto key=identity(device);if (!key) return false;
        std::vector<ComPtr<ID3D11Device>> owners_found;
        {
            std::scoped_lock lock(owner_mutex);
            for (const auto& [swapchain,entry]:owner_registry->sr_destinations) {
                static_cast<void>(swapchain);
                for (const auto& image:entry.images) {
                    ComPtr<ID3D11Device> owner;image->GetDevice(owner.GetAddressOf());
                    if (identity(owner.Get()).Get()==key.Get()) return true;
                    if (owner) owners_found.push_back(std::move(owner));
                }
            }
        }
        for (const auto& owner : owners_found) {
            if (same_d3d11_device(owner.Get(), device)) return true;
        }
    } catch (...) {} return false;
}
std::uint64_t register_d3d11_sr_frame(const std::shared_ptr<D3D11SuperResolutionFrame>& frame) noexcept {
    try {
        if (!frame) return 0;
        std::scoped_lock lock(owner_mutex);
        if (!owner_registry->sr_frame) return 0;
        const auto id=owner_registry->sr_frame++;
        owner_registry->sr_frames.emplace(id,frame);
        owner_registry->sr_pending.store(true,std::memory_order_release); return id;
    } catch (...) {} return 0;
}
void retire_d3d11_sr_frame(std::uint64_t frame) noexcept {
    try {
        std::scoped_lock lock(owner_mutex);owner_registry->sr_frames.erase(frame);
        owner_registry->sr_pending.store(!owner_registry->sr_frames.empty(),std::memory_order_release);
    } catch (...) {}
}
bool d3d11_sr_pending() noexcept {return owner_registry->sr_pending.load(std::memory_order_acquire);}
std::shared_ptr<D3D11SuperResolutionFrame> resolve_d3d11_sr_frame(std::uint64_t frame) noexcept {
    try {
        std::scoped_lock lock(owner_mutex);const auto found=owner_registry->sr_frames.find(frame);
        return found==owner_registry->sr_frames.end()?nullptr:found->second.lock();
    } catch (...) {return {};}
}
void clear_d3d11_sr_origin(ID3D11Resource* resource) noexcept {
    if (resource) resource->SetPrivateData(sr_origin_guid,0,nullptr);
}
void set_d3d11_sr_origin(ID3D11Resource* resource,const D3D11SuperResolutionOrigin& origin) noexcept {
    D3D11_TEXTURE2D_DESC desc{};
    if (!origin.frame || !shape(resource,desc) || desc.Width!=origin.width || desc.Height!=origin.height) {
        clear_d3d11_sr_origin(resource);return;
    }
    resource->SetPrivateData(sr_origin_guid,sizeof(origin),&origin);
}
D3D11SuperResolutionOrigin get_d3d11_sr_origin(ID3D11Resource* resource) noexcept {
    D3D11SuperResolutionOrigin origin{};UINT size=sizeof(origin);D3D11_TEXTURE2D_DESC desc{};
    if (!resource || FAILED(resource->GetPrivateData(sr_origin_guid,&size,&origin)) || size!=sizeof(origin) ||
        !shape(resource,desc) || desc.Width!=origin.width || desc.Height!=origin.height ||
        !resolve_d3d11_sr_frame(origin.frame)) return {};
    return origin;
}
HRESULT acquire_d3d11_guide_owner(ID3D11Device* source, ID3D12Device** device, ID3D12CommandQueue** queue,
    std::uint64_t* generation,std::shared_ptr<D3D11GuideCaptureOwner>* retained_capture) noexcept {
    if (!device || !queue || !generation) return E_INVALIDARG;
    *device=nullptr; *queue=nullptr; *generation=0;
    try {
        auto key=identity(source);
        std::uintptr_t matched_session{};
        const HRESULT lookup=find_owner_session(source, key.Get(), &matched_session);
        if (FAILED(lookup)) return lookup;
        std::shared_ptr<D3D11GuideCaptureOwner> capture;
        {
            std::scoped_lock lock(owner_mutex);
            const auto found=owners.find(matched_session);
            if (found==owners.end()) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
            capture=found->second.capture.lock();
            if(found->second.capture_owned&&!capture)return HRESULT_FROM_WIN32(ERROR_NOT_READY);
            found->second.device.CopyTo(device);found->second.queue.CopyTo(queue);*generation=found->second.generation;
        }
        // Replacing a caller's old lease may unregister it: never do that while
        // holding the registry mutex.
        if(retained_capture)*retained_capture=std::move(capture);
        return S_OK;
    } catch (...) { return E_FAIL; }
}
HRESULT create_d3d11_guide_capture_owner(ID3D11Device* source,
    std::shared_ptr<D3D11GuideCaptureOwner>& output) noexcept {
    output.reset();
    if(!source)return E_POINTER;
    try {
        // Only features using this exact native D3D11 source share a bridge.
        // A weak cache lets the last feature release it after GPU retirement.
        struct Cache {
            std::mutex mutex;
            std::unordered_map<IUnknown*,std::weak_ptr<D3D11GuideCaptureOwner>> sources;
        };
        static auto& cache=*new Cache;
        auto key=identity(source);if(!key)return E_INVALIDARG;
        std::scoped_lock lock(cache.mutex);
        std::erase_if(cache.sources,[](const auto& entry){return entry.second.expired();});
        if(const auto found=cache.sources.find(key.Get());found!=cache.sources.end()) {
            output=found->second.lock();if(output)return S_OK;
        }
        {
            std::uintptr_t existing_session{};
            const HRESULT existing=find_owner_session(source, key.Get(), &existing_session);
            if(SUCCEEDED(existing) || existing==E_UNEXPECTED)return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
        }
        ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;
        const auto result=create_d3d12_device_for_d3d11(source,&device,&queue);
        if(FAILED(result))return result;
        auto owner=std::make_shared<D3D11GuideCaptureOwner>();
        const auto session=reinterpret_cast<std::uintptr_t>(owner.get());
        register_d3d11_guide_owner(session,source,device.Get(),queue.Get());
        // Registration can fail closed (e.g. a device/queue mismatch). Never
        // return a lease which appears usable but has no authoritative owner.
        {
            std::scoped_lock registered_lock(owner_mutex);
            owner->registered=owners.contains(session);
            if(owner->registered) {
                owners.at(session).capture=owner;
                owners.at(session).capture_owned=true;
            }
        }
        if(!owner->registered)return E_FAIL;
        cache.sources[key.Get()]=owner;output=std::move(owner);return S_OK;
    } catch (...) {return E_FAIL;}
}
bool claim_d3d11_guides(ID3D11Device* source, std::uint64_t generation) noexcept {
    try {
        auto key=identity(source);
        std::uintptr_t matched_session{};
        if (FAILED(find_owner_session(source, key.Get(), &matched_session))) return false;
        std::scoped_lock lock(owner_mutex);
        const auto found=owners.find(matched_session);
        if (found!=owners.end() && found->second.generation==generation) { found->second.claimed=true; return true; }
    } catch (...) {} return false;
}
bool admit_d3d11_luke_camera_context(ID3D11Device* source,std::uint64_t generation,
    const std::shared_ptr<const DlssMotionVectorFrame>& frame,std::uint32_t* rejection) noexcept {
    if(rejection)*rejection=0;
    const auto refuse=[&](std::uint32_t reason){if(rejection)*rejection=reason;return false;};
    if(!frame||!frame->publication||!frame->camera_data_valid||!frame->camera_matrices_valid||
        !frame->camera_frame_token_valid||!frame->source_clock_sequence||
        frame->source_clock_owner!=reinterpret_cast<std::uintptr_t>(source))return refuse(1);
    try {
        std::uint32_t lookup{};
        const auto submitted=resolve_dlss_guide_publication(frame->stream,frame->publication,frame->producer_queue.Get(),&lookup);
        if(!submitted||!submitted->producer_fence||!submitted->producer_fence_value)return refuse(100+lookup);
        auto key=identity(source);
        std::uintptr_t matched_session{};
        const HRESULT session_lookup=find_owner_session(source, key.Get(), &matched_session);
        if(session_lookup==E_UNEXPECTED)return refuse(2);
        if(FAILED(session_lookup))return refuse(3);
        std::scoped_lock lock(owner_mutex);
        const auto it=owners.find(matched_session);
        if(it==owners.end())return refuse(3);
        Owner* found=&it->second;
        if(found->generation!=generation)return refuse(4);
        if(!found->capture_owned)return refuse(5);
        if(!found->claimed)return refuse(6);
        if(found->capture.expired())return refuse(7);
        if(frame->producer_queue.Get()!=found->queue.Get())return refuse(8);
        if(frame->verified_producer_device.Get()!=found->device.Get())return refuse(9);
        found->luke_camera=true;return true;
    }catch(...){return refuse(10);}
}
bool query_d3d11_luke_camera_context(ID3D12Device** device,ID3D12CommandQueue** queue) noexcept {
    if(!device||!queue)return false;*device=nullptr;*queue=nullptr;
    try {
        std::shared_ptr<D3D11GuideCaptureOwner> capture;
        std::scoped_lock lock(owner_mutex);const Owner* found{};
        for(const auto& [session,owner]:owners) {
            static_cast<void>(session);
            if(owner.luke_camera&&owner.claimed&&owner.capture_owned&&!owner.capture.expired()) {
                if(found)return false;found=&owner;
            }
        }
        if(!found)return false;
        capture=found->capture.lock();if(!capture)return false;
        found->device.CopyTo(device);found->queue.CopyTo(queue);return true;
    }catch(...){return false;}
}
bool d3d11_guides_claimed(ID3D11Device* source) noexcept {
    try {
        auto key=identity(source);
        std::uintptr_t matched_session{};
        if (FAILED(find_owner_session(source, key.Get(), &matched_session))) return false;
        std::scoped_lock lock(owner_mutex);
        const auto found=owners.find(matched_session);
        return found!=owners.end() && found->second.claimed;
    } catch (...) {return false;}
}
void clear_d3d11_guide_receipt(ID3D11Resource* resource) noexcept {
    if (resource) resource->SetPrivateData(receipt_guid,0,nullptr);
}
void set_d3d11_guide_receipt(ID3D11Resource* resource, const D3D11GuideReceipt& receipt) noexcept {
    D3D11_TEXTURE2D_DESC description{};
    if (!receipt.owner || !receipt.stream || !receipt.publication || !shape(resource,description) ||
        description.Width!=receipt.width || description.Height!=receipt.height) { clear_d3d11_guide_receipt(resource); return; }
    resource->SetPrivateData(receipt_guid,sizeof(receipt),&receipt);
}
D3D11GuideReceipt get_d3d11_guide_receipt(ID3D11Resource* resource) noexcept {
    D3D11GuideReceipt receipt{}; UINT size=sizeof(receipt);
    if (!resource || FAILED(resource->GetPrivateData(receipt_guid,&size,&receipt)) || size!=sizeof(receipt)) return {};
    D3D11_TEXTURE2D_DESC description{};
    if (!shape(resource,description) || description.Width!=receipt.width || description.Height!=receipt.height) return {};
    return receipt;
}
bool propagate_d3d11_guide_receipt(ID3D11Resource* destination, ID3D11Resource* source) noexcept {
    const auto receipt=get_d3d11_guide_receipt(source);
    set_d3d11_guide_receipt(destination,receipt);
    return get_d3d11_guide_receipt(destination).publication!=0;
}
std::shared_ptr<const DlssMotionVectorSet> resolve_d3d11_dlss_guides(ID3D11Resource* resource, ID3D12CommandQueue* consumer) noexcept {
    try {
        const auto receipt=get_d3d11_guide_receipt(resource);
        ComPtr<ID3D11Device> source; if (!resource || !receipt.publication) return {};
        resource->GetDevice(source.GetAddressOf());
        ComPtr<ID3D12Device> device; ComPtr<ID3D12CommandQueue> queue; std::uint64_t generation{};
        if (FAILED(acquire_d3d11_guide_owner(source.Get(),device.GetAddressOf(),queue.GetAddressOf(),&generation)) || generation!=receipt.owner ||
            identity(queue.Get()).Get()!=identity(consumer).Get()) return {};
        auto frame=resolve_dlss_guide_publication(receipt.stream,receipt.publication,consumer);
        if (!frame) return {};
        auto result=std::make_shared<DlssMotionVectorSet>(); result->eye_count=1; result->eyes[0]=std::move(frame); return result;
    } catch (...) { return {}; }
}
}

#pragma once
#include "xrfg/luke_depth_format.hpp"
#include <d3d12.h>

namespace DlssNr {
inline DXGI_FORMAT NrTypedGuideFormat(DXGI_FORMAT f) noexcept {
    // The private copy must be shader-readable when NR resizes its guides.
    // Keep the depth plane's numeric format, including typed DSV sources.
    if (const auto depth = xrfg::luke_depth_format(f); depth.srv != DXGI_FORMAT_UNKNOWN)
        return depth.srv;
    switch (f) {
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}
inline bool NrGuideShapeMatches(const D3D12_RESOURCE_DESC& snapshot,
                               const D3D12_RESOURCE_DESC& source,
                               UINT expectedMips) noexcept {
    return snapshot.Dimension == source.Dimension && snapshot.Width == source.Width &&
        snapshot.Height == source.Height && snapshot.DepthOrArraySize == 1 &&
        snapshot.MipLevels == expectedMips && snapshot.Format == NrTypedGuideFormat(source.Format) &&
        snapshot.SampleDesc.Count == source.SampleDesc.Count &&
        snapshot.SampleDesc.Quality == source.SampleDesc.Quality;
}
// Called only after this NR handle's exact recording/submission has retired.
// Both typed and typeless inputs become private, per-handle GPU snapshots.
// Copy and state restoration are on the caller's original command list.
template<class Transition, class Retire>
inline HRESULT SnapshotNrGuide(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
                               ID3D12Resource* source, ID3D12Resource** snapshot,
                               Transition transition, Retire retire) {
    if (!device || !commands || !source || !snapshot) return E_POINTER;
    auto desc = source->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || !desc.DepthOrArraySize || desc.SampleDesc.Count!=1)return E_INVALIDARG;
    const bool array=desc.DepthOrArraySize>1;
    bool single_plane = false;
    if(array || desc.MipLevels>1) {
        D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format};
        if(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&format,sizeof(format))) && format.PlaneCount==1) {
            single_plane = true;
        } else if (array) {
            return E_INVALIDARG;
        }
    }
    const UINT target_mips = (single_plane && desc.MipLevels > 1) ? 1u : desc.MipLevels;
    const bool copy_mip0_only = array || target_mips != desc.MipLevels;
    if (*snapshot && !NrGuideShapeMatches((*snapshot)->GetDesc(), desc, target_mips)) retire(*snapshot);
    if (!*snapshot) {
        desc.DepthOrArraySize=1;
        desc.MipLevels = target_mips;
        desc.Format = NrTypedGuideFormat(desc.Format);
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const HRESULT result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(snapshot));
        if (FAILED(result)) return result;
    }
    if(copy_mip0_only) {
        // The D3D12 NGX resource parameter has no array-slice selector and NR
        // only samples mip 0. Match base subresource 0 and leave other slices
        // and mips untouched.
        transition(commands, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_SOURCE, L"guide-source-copy-begin", 0);
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=source;to.pResource=*snapshot;
        from.Type=to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex=to.SubresourceIndex=0;
        commands->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        transition(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"guide-source-copy-end", 0);
    } else {
        transition(commands, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_SOURCE, L"guide-source-copy-begin", D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        commands->CopyResource(*snapshot, source);
        transition(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"guide-source-copy-end", D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    }
    transition(commands, *snapshot, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"guide-clone-ready", D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    return S_OK;
}
}

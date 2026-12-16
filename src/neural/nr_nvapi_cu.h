#pragma once
// Minimal ABI-compatible declarations for NVIDIA's CUDA-on-D3D12 and GPU
// architecture NvAPI entry points, resolved dynamically from System32\nvapi64.dll
// via nvapi_QueryInterface. No NVIDIA SDK headers or static libs are linked.

#include <d3d12.h>
#include <cstddef>
#include <cstdint>

#pragma pack(push, 8)

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t NvU32;
typedef uint64_t NvU64;

typedef enum _NvAPI_Status {
    NVAPI_OK = 0,
    NVAPI_ERROR = -1,
    NVAPI_LIBRARY_NOT_FOUND = -2,
    NVAPI_NO_IMPLEMENTATION = -3,
    NVAPI_API_NOT_INITIALIZED = -4,
    NVAPI_INVALID_ARGUMENT = -5
} NvAPI_Status;

struct NvPhysicalGpuHandle__;
typedef struct NvPhysicalGpuHandle__* NvPhysicalGpuHandle;

struct NvLogicalGpuHandle__;
typedef struct NvLogicalGpuHandle__* NvLogicalGpuHandle;

struct NVDX_ObjectHandle__;
typedef struct NVDX_ObjectHandle__* NVDX_ObjectHandle;

#define NVAPI_MAX_PHYSICAL_GPUS 64
#define MAKE_NVAPI_VERSION(typeName, ver) (NvU32)(sizeof(typeName) | ((ver) << 16))

typedef enum _NV_GPU_ARCHITECTURE_ID {
    NV_GPU_ARCHITECTURE_GA100 = 0x00000170,
    NV_GPU_ARCHITECTURE_AD100 = 0x00000190,
    NV_GPU_ARCHITECTURE_GB200 = 0x000001B0
} NV_GPU_ARCHITECTURE_ID;

typedef enum _NV_GPU_ARCH_IMPLEMENTATION_ID {
    NV_GPU_ARCH_IMPLEMENTATION_GA100 = 0x00000000
} NV_GPU_ARCH_IMPLEMENTATION_ID;

typedef struct _NV_GPU_ARCH_INFO_V2 {
    NvU32 version;
    NvU32 architecture;
    NvU32 implementation;
    NvU32 revision;
} NV_GPU_ARCH_INFO_V2;

typedef NV_GPU_ARCH_INFO_V2 NV_GPU_ARCH_INFO;
#define NV_GPU_ARCH_INFO_VER_2 MAKE_NVAPI_VERSION(NV_GPU_ARCH_INFO_V2, 2)
#define NV_GPU_ARCH_INFO_VER NV_GPU_ARCH_INFO_VER_2

typedef struct _NV_LOGICAL_GPU_DATA_V1 {
    NvU32 version;
    void* pOSAdapterId;
    NvU32 physicalGpuCount;
    NvPhysicalGpuHandle physicalGpuHandles[NVAPI_MAX_PHYSICAL_GPUS];
    NvU32 reserved[8];
} NV_LOGICAL_GPU_DATA_V1;

typedef NV_LOGICAL_GPU_DATA_V1 NV_LOGICAL_GPU_DATA;
#define NV_LOGICAL_GPU_DATA_VER1 MAKE_NVAPI_VERSION(NV_LOGICAL_GPU_DATA_V1, 1)
#define NV_LOGICAL_GPU_DATA_VER NV_LOGICAL_GPU_DATA_VER1

typedef struct _NVAPI_D3D12_GET_CUDA_MERGED_TEXTURE_SAMPLER_OBJECT_PARAMS {
    size_t structSizeIn;
    size_t structSizeOut;
    ID3D12Device* pDevice;
    D3D12_CPU_DESCRIPTOR_HANDLE texDesc;
    D3D12_CPU_DESCRIPTOR_HANDLE smpDesc;
    NvU64 textureHandle;
} NVAPI_D3D12_GET_CUDA_MERGED_TEXTURE_SAMPLER_OBJECT_PARAMS;

typedef enum _NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_TYPE {
    NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_SURFACE = 0,
    NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_TEXTURE = 1,
    NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_SAMPLER = 2
} NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_TYPE;

typedef struct _NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_PARAMS {
    size_t structSizeIn;
    size_t structSizeOut;
    ID3D12Device* pDevice;
    NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_TYPE type;
    D3D12_CPU_DESCRIPTOR_HANDLE desc;
    NvU64 handle;
} NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_PARAMS;

typedef struct _NVAPI_DIM3 {
    NvU32 x;
    NvU32 y;
    NvU32 z;
} NVAPI_DIM3;

typedef struct _NVAPI_CU_KERNEL_LAUNCH_PARAMS {
    NVDX_ObjectHandle hFunction;
    NVAPI_DIM3 gridDim;
    NVAPI_DIM3 blockDim;
    NvU32 dynSharedMemBytes;
    const void* pParams;
    NvU32 paramSize;
} NVAPI_CU_KERNEL_LAUNCH_PARAMS;

typedef NvAPI_Status(__cdecl* PFN_NvAPI_Initialize)(void);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_EnumPhysicalGPUs)(
    NvPhysicalGpuHandle nvGPUHandle[NVAPI_MAX_PHYSICAL_GPUS], NvU32* pGpuCount);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_GetLogicalGPUFromPhysicalGPU)(
    NvPhysicalGpuHandle hPhysicalGPU, NvLogicalGpuHandle* pLogicalGPU);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_GPU_GetLogicalGpuInfo)(
    NvLogicalGpuHandle hLogicalGpu, NV_LOGICAL_GPU_DATA* pLogicalGpuData);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_GPU_GetArchInfo)(
    NvPhysicalGpuHandle hPhysicalGpu, NV_GPU_ARCH_INFO* pGpuArchInfo);

typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_CreateCuModule)(
    ID3D12Device* pDevice, const void* pBlob, NvU32 size, NVDX_ObjectHandle* phModule);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_CreateCuFunction)(
    ID3D12Device* pDevice, NVDX_ObjectHandle hModule, const char* pName, NVDX_ObjectHandle* phFunction);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_LaunchCuKernelChain)(
    ID3D12GraphicsCommandList* pCommandList, const NVAPI_CU_KERNEL_LAUNCH_PARAMS* pKernels, NvU32 numKernels);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_GetCudaMergedTextureSamplerObject)(
    NVAPI_D3D12_GET_CUDA_MERGED_TEXTURE_SAMPLER_OBJECT_PARAMS* pParams);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_GetCudaIndependentDescriptorObject)(
    NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_PARAMS* pParams);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_DestroyCuModule)(
    ID3D12Device* pDevice, NVDX_ObjectHandle hModule);
typedef NvAPI_Status(__cdecl* PFN_NvAPI_D3D12_DestroyCuFunction)(
    ID3D12Device* pDevice, NVDX_ObjectHandle hFunction);

#ifdef __cplusplus
}
#endif

#pragma pack(pop)

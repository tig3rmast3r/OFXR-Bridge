#include <cuda_fp16.h>
#include <math.h>

// Packed D3D12 buffers use NCHW half. The engine requires float and zero
// padding on the right and bottom to a multiple of 32.
extern "C" __global__ void expand(const half* src, float* dst, int w, int h, int pw, int ph) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    const int c = blockIdx.z;
    if (x < pw && y < ph)
        dst[(c * ph + y) * pw + x] = x < w && y < h ? __half2float(src[(c * h + y) * w + x]) : 0.f;
}

extern "C" __global__ void combine(const float* flow, const float* logits, half* dst,
                                   int w, int h, int pw, int ph) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    const int eye = blockIdx.z;
    if (x >= w || y >= h) return;
    const int i = y * pw + x;
    const int j = y * w + x;
    for (int c = 0; c < 4; ++c)
        dst[(eye * 5 + c) * h * w + j] = __float2half(flow[(eye * 4 + c) * ph * pw + i]);
    dst[(eye * 5 + 4) * h * w + j] = __float2half(1.f / (1.f + expf(-logits[eye * ph * pw + i])));
}

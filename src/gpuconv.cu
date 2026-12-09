// The GPU conversion of a decoded NVDEC frame to v210 (PLAYER_GPU_FLOWS): one thread per v210
// group (6 pixels, 16 bytes) of one output line, the arithmetic of gpuconv_math.h (the CPU
// reference computes the same integers). Compiled at image build with nvcc to a fatbin (cubins
// and PTX) that the playout embeds and loads through the driver API; the runtime needs no CUDA
// toolkit.
#include "gpuconv_math.h"

extern "C" __global__ void mtp_v210_convert(GcParams p) {
    const int g = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y;
    if (y >= p.out_h || g * 16 >= p.out_stride) return;
    uint4* dst = reinterpret_cast<uint4*>(p.out + static_cast<long long>(y) * p.out_stride) + g;
    const int groups = (p.out_w + 5) / 6;
    if (g >= groups) {
        *dst = make_uint4(0u, 0u, 0u, 0u);  // the line's padding (pack_v210_line zeroes it)
        return;
    }
    unsigned int w[4];
    gc_group(p, g, y, w);
    *dst = make_uint4(w[0], w[1], w[2], w[3]);
}

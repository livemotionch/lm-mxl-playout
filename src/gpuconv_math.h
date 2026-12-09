// The per-sample arithmetic of the GPU conversion (NVDEC 4:2:0 frame -> v210 at the output
// format), shared by the CUDA kernel (gpuconv.cu) and the CPU reference (gpuconv.cpp), so both
// compute the same integers. It is libswscale's (FFmpeg 6.1) path for this conversion: the
// horizontal scaler to 15-bit intermediates (hScale8To15 / hScale16To15), then the vertical
// scaler to 10 bits (yuv2planeX_10), with the filters of gpuconv.cpp (initFilter, bicubic).
// Plain C, no includes: nvcc compiles it without the host's headers.
#ifndef MTP_GPUCONV_MATH_H
#define MTP_GPUCONV_MATH_H

#ifdef __CUDACC__
#define GC_FN __host__ __device__ __forceinline__
#else
#define GC_FN inline
#endif

// One direction of a scaler: output sample i reads `size` source samples from pos[i] on, with
// the weights coeff[i * size ...] (14-bit for horizontal, 12-bit for vertical filters).
struct GcFilter {
    const int* pos;
    const short* coeff;
    int size;
    int pad;
};

struct GcParams {
    // The source frame (NV12 / P010 / P016 as NVDEC writes it): luma, then interleaved Cb Cr.
    const unsigned char* y;
    const unsigned char* uv;
    int y_pitch;   // bytes
    int uv_pitch;  // bytes
    int bytes;     // 1 (NV12) or 2 (P010 / P016)
    int pre_shift; // the input reader's shift (P010: >> 6), 0 for NV12 and P016
    int h_shift;   // the horizontal scaler's shift to 15 bits: 7 (8-bit), 9 (10-bit), 15 (16-bit)
    int pad0;
    // The output: v210 lines of `out_stride` bytes, `out_w` x `out_h` pixels.
    unsigned char* out;
    int out_stride;
    int out_w;
    int out_h;
    // The scaled picture (scaled_w x scaled_h) has its pixel (0, 0) at output (dst_x, dst_y):
    // positive for a letterbox (fit), negative for a crop (fill). Outside it: pad_y / pad_c.
    int scaled_w;
    int scaled_h;
    int dst_x;  // even
    int dst_y;
    int pad_y;
    int pad_c;
    int pad1;
    GcFilter h_luma, v_luma, h_chroma, v_chroma;
};

// Source sample (plane 0: luma at column `col`; 1: Cb, 2: Cr at chroma column `col`).
GC_FN int gc_src(const GcParams& p, int plane, int row, int col) {
    const unsigned char* line = plane == 0 ? p.y + (long long)row * p.y_pitch : p.uv + (long long)row * p.uv_pitch;
    const int idx = plane == 0 ? col : col * 2 + (plane - 1);
    if (p.bytes == 1) return line[idx];
    return ((const unsigned short*)line)[idx] >> p.pre_shift;
}

// The horizontal scaler's 15-bit intermediate of source row `row` at scaled column `x`.
GC_FN int gc_hscale(const GcParams& p, int plane, const GcFilter& f, int row, int x) {
    const int pos = f.pos[x];
    const short* c = f.coeff + (long long)x * f.size;
    int val = 0;
    for (int k = 0; k < f.size; ++k) val += gc_src(p, plane, row, pos + k) * c[k];
    val >>= p.h_shift;
    return val < 32767 ? val : 32767;
}

// The 10-bit output sample at scaled column `x`, row `y` (yuv2planeX_10: 12-bit weights, a
// rounding of 1 << 16, >> 17, clipped to 0..1023). A 1-tap filter of weight 4096 gives the same
// value as yuv2plane1_10, (v + 16) >> 5.
GC_FN int gc_sample(const GcParams& p, int plane, const GcFilter& h, const GcFilter& v, int x, int y) {
    const int pos = v.pos[y];
    const short* c = v.coeff + (long long)y * v.size;
    int val = 1 << 16;
    for (int j = 0; j < v.size; ++j) val += gc_hscale(p, plane, h, pos + j, x) * c[j];
    val >>= 17;
    return val < 0 ? 0 : (val > 1023 ? 1023 : val);
}

// Luma of output pixel (x, y): the scaled picture where it covers the pixel, else pad.
GC_FN int gc_luma(const GcParams& p, int x, int y) {
    const int sx = x - p.dst_x, sy = y - p.dst_y;
    if (sx < 0 || sy < 0 || sx >= p.scaled_w || sy >= p.scaled_h) return p.pad_y;
    return gc_sample(p, 0, p.h_luma, p.v_luma, sx, sy);
}

// Chroma (plane 1 Cb, 2 Cr) of output pixel pair (x, x + 1), x even.
GC_FN int gc_chroma(const GcParams& p, int plane, int x, int y) {
    const int sx = x - p.dst_x, sy = y - p.dst_y;
    if (sx < 0 || sy < 0 || sx >= p.scaled_w || sy >= p.scaled_h) return p.pad_c;
    return gc_sample(p, plane, p.h_chroma, p.v_chroma, sx >> 1, sy);
}

// One v210 group (6 pixels from x0 = 6 * group, 16 bytes) of output row y, as pack_v210_line
// packs it: luma past the width 0, chroma past the width 512.
GC_FN void gc_group(const GcParams& p, int group, int y, unsigned int w[4]) {
    const int x0 = group * 6;
    unsigned int Y[6], Cb[3], Cr[3];
    for (int i = 0; i < 6; ++i) Y[i] = x0 + i < p.out_w ? (unsigned int)gc_luma(p, x0 + i, y) : 0u;
    for (int i = 0; i < 3; ++i) {
        const int x = x0 + 2 * i;
        Cb[i] = x < p.out_w ? (unsigned int)gc_chroma(p, 1, x, y) : 512u;
        Cr[i] = x < p.out_w ? (unsigned int)gc_chroma(p, 2, x, y) : 512u;
    }
    w[0] = Cb[0] | (Y[0] << 10) | (Cr[0] << 20);
    w[1] = Y[1] | (Cb[1] << 10) | (Y[2] << 20);
    w[2] = Cr[1] | (Y[3] << 10) | (Cb[2] << 20);
    w[3] = Y[4] | (Cr[2] << 10) | (Y[5] << 20);
}

#endif

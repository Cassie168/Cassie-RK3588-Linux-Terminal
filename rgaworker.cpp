#include "rgaworker.h"

#include <iostream>

/* 将 V4L2 导出的 NV12 DMA-BUF 转换、缩放并旋转到竖屏 DRM 映射。 */
int RgaWorker::convert(int src_fd, void *dst_ptr, int src_w, int src_h,
                       int src_wstride,
                       int dst_w, int dst_h, int dst_wstride) {
    /* stride 不能小于可见宽度，否则 RGA 会按错误的行边界访问图像。 */
    if (src_fd < 0 || !dst_ptr || src_w <= 0 || src_h <= 0 ||
        src_wstride < src_w || dst_w <= 0 || dst_h <= 0 ||
        dst_wstride < dst_w) {
        return -1;
    }

    /*
     * 1. 包装源图像。
     * 源图像直接包装 V4L2 导出的 DMA-BUF FD，不把 4K NV12 数据复制到用户缓冲区。
     * RK_FORMAT_YCbCr_420_SP 对应当前摄像头协商得到的 NV12 格式。
     */
    rga_buffer_t src_buf = wrapbuffer_fd(
        src_fd, src_w, src_h, RK_FORMAT_YCbCr_420_SP, src_wstride, src_h);

    /* 2. 包装目标图像；BGRA8888 与 DRM 32 bpp、QImage::Format_RGB32 布局匹配。 */
    rga_buffer_t dst_buf = wrapbuffer_virtualaddr(
        dst_ptr, dst_w, dst_h, RK_FORMAT_BGRA_8888, dst_wstride, dst_h);

    /*
     * 3. 通过复合操作完成缩放、格式转换和 270° 旋转，
     *    将 16:9 源帧铺满 9:16 目标帧。
     */
    rga_buffer_t pat_buf = {};
    im_rect src_rect = { 0, 0, src_w, src_h };
    im_rect dst_rect = { 0, 0, dst_w, dst_h };
    im_rect pat_rect = {};
    im_opt_t options = {};

    const int ret = improcess(src_buf, dst_buf, pat_buf,
                              src_rect, dst_rect, pat_rect,
                              -1, nullptr, &options,
                              IM_HAL_TRANSFORM_ROT_270);

    if (ret <= 0) {
        std::cerr << "[RGA] convert failed: " << ret << std::endl;
        return -1;
    }
    return 0;
}
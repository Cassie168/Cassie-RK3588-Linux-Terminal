#ifndef RGAWORKER_H
#define RGAWORKER_H

#include <cstddef>
#include <cstring>

#include "im2d.h"

/*
 * 源帧通过 V4L2 导出的 DMA-BUF FD 交给 RGA，目标帧使用 DRM dumb buffer
 * 的用户态映射。convert() 在一次硬件操作中完成 NV12 到 BGRA8888 的
 * 格式转换、尺寸缩放和竖屏旋转。
 */

class RgaWorker {
  public:
    /*
     * 完成 NV12 到 BGRA8888 的格式转换、尺寸缩放和竖屏旋转。
     * src_fd 是 V4L2 缓冲区导出的 DMA-BUF FD。
     * dst_ptr 是 DRM 目标缓冲区的映射地址。
     * src_wstride 和 dst_wstride 均为像素步幅，可能大于图像的实际宽度。
     */
    int convert(int src_fd, void *dst_ptr, int src_w, int src_h,
                int src_wstride,
                int dst_w, int dst_h, int dst_wstride);
};

#endif // RGAWORKER_H
#include "videodisplaywidget.h"

#include <QPaintEvent>
#include <QPainter>

/* 创建始终覆盖背景的视频画布，避免帧间残留未重绘区域。 */
VideoDisplayWidget::VideoDisplayWidget(QWidget *parent)
    : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

/* 保存外部 DRM 映射的非拥有型图像视图，并调度一次异步绘制。 */
void VideoDisplayWidget::setFrame(const QImage &frame) {
    m_frame = frame;
    update();   // 通知 Qt 当前控件需要重新绘制，此时图像还没有完成绘制
}

/* 丢弃外部映射引用，并请求将显示区域恢复为黑色。 */
void VideoDisplayWidget::clearFrame() {
    if (m_frame.isNull())
        return;

    m_frame = QImage();
    update();
}

/* 绘制图像 
   保持宽高比绘制当前帧，完成后通知视频线程解除缓冲区背压*/
void VideoDisplayWidget::paintEvent(QPaintEvent *event) {
    Q_UNUSED(event)

    bool releaseFrame = false;
    /* QPainter 先在独立作用域内析构，随后才允许视频线程复用底层映射。 */
    {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::black);

        if (!m_frame.isNull()) {
            releaseFrame = true;
            const QSize targetSize = m_frame.size().scaled(size(), Qt::KeepAspectRatio);
            const QRect targetRect(QPoint((width() - targetSize.width()) / 2,
                                          (height() - targetSize.height()) / 2),
                                   targetSize);
            painter.drawImage(targetRect, m_frame);
        }
    }

    /* 释放背压前丢弃外部内存视图，避免后续重绘访问已复用的 DRM 缓冲区。 */
    if (releaseFrame) {
        m_frame = QImage();
        emit framePainted();
    }
}
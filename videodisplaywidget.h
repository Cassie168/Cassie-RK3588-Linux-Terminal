#ifndef VIDEODISPLAYWIDGET_H
#define VIDEODISPLAYWIDGET_H

#include <QImage>
#include <QWidget>

class QPaintEvent;

/*
 * 专门显示 VideoWorker 发布的 DRM 映射帧。
 * QImage 只包装外部像素内存，绘制完成后通过 framePainted() 释放背压。
 */
class VideoDisplayWidget : public QWidget {
    Q_OBJECT

  public:
    explicit VideoDisplayWidget(QWidget *parent = nullptr);

    /* 接收一份不拥有像素内存的 QImage 视图并请求重绘。 */
    void setFrame(const QImage &frame);
    /* 页面隐藏或程序退出前清除对 DRM 映射内存的引用。 */
    void clearFrame();

  signals:
    /* 当前帧已经绘制完成，视频线程可以复用对应缓冲区。 */
    void framePainted();

  protected:
    /* 绘制结束前始终持有当前外部图像视图。 */
    void paintEvent(QPaintEvent *event) override;

  private:
    QImage m_frame;
};

#endif // VIDEODISPLAYWIDGET_H
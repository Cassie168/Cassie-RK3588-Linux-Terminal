#ifndef SNAPSHOTWORKER_H
#define SNAPSHOTWORKER_H

#include <QImage>
#include <QObject>
#include <QString>

/*
 * 在独立线程中编码并保存抓拍图像。
 * VideoWorker 交付的 QImage 拥有独立像素内存，保存期间不引用
 * 视频线程管理的 DRM 缓冲区。
 */
class SnapshotWorker : public QObject {
    Q_OBJECT

  public:
    explicit SnapshotWorker(QObject *parent = nullptr);

  signals:
    /* 图片保存成功。 */
    void snapshotSaved(QString filePath);

    /* 图片保存失败。 */
    void snapshotFailed(QString reason, QString filePath);

  public slots:
    /* 在独立保存线程中完成 JPEG 编码和文件写入。 */
    void saveSnapshot(QImage image, QString filePath);

    /* 等待已排队的保存任务完成。 */
    void flush();
};

#endif // SNAPSHOTWORKER_H
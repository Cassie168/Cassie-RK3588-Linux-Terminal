#ifndef SNAPSHOTWORKER_H
#define SNAPSHOTWORKER_H

#include <QImage>
#include <QObject>
#include <QString>

/*
 * 在独立的工作线程中，将抓拍到的图像编码为 JPEG 图片并保存到本地文件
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
    /* 设置图片保存线程的名称和小核亲和性 */
    void initializeThread();

    /* 在独立保存线程中完成 JPEG 编码和文件写入。 */
    void saveSnapshot(QImage image, QString filePath);

    /* 等待已排队的保存任务完成。 */
    void flush();
};

#endif // SNAPSHOTWORKER_H
#include "snapshotworker.h"
#include "cpuaffinitymanager.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageWriter>

/*
 * 在独立的工作线程中，将抓拍到的图像编码为 JPEG 图片并保存到本地文件
 */
/* 构造图片保存工作对象。 */
SnapshotWorker::SnapshotWorker(QObject *parent)
    : QObject(parent) {
}

/* 为图片编码线程设置名称并限制到小核集群。 */
void SnapshotWorker::initializeThread() {
    CpuAffinityManager::setThreadName("Thread_Snapshot");
    CpuAffinityManager::bindToCores({ 0, 1, 2, 3 });
}

/* 校验图像、创建目标目录，并将抓拍帧编码为 JPEG 文件。 */
void SnapshotWorker::saveSnapshot(QImage image, QString filePath) {
    /* 空图像不交给编码器，直接保留明确的失败原因。 */
    if (image.isNull()) {
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED reason=invalid_image path=%1")
                   .arg(filePath);
        emit snapshotFailed(QStringLiteral("invalid_image"), filePath);
        return;
    }

    /* mkpath() 同时处理 snapshots 等尚不存在的父目录。 */
    const QFileInfo fileInfo(filePath);
    QDir directory;
    if (!directory.mkpath(fileInfo.absolutePath())) { // 创建图片保存目录
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED "
                              "reason=create_directory_failed path=%1")
                   .arg(filePath);
        emit snapshotFailed(QStringLiteral("create_directory_failed"), filePath);
        return;
    }

    /* QImageWriter 在当前工作线程内同步完成 JPEG 编码和文件写入。 */
    QImageWriter writer(filePath, QByteArrayLiteral("jpeg")); // 将图像编码为 JPEG 格式
    writer.setQuality(90);
    if (!writer.write(image)) {
        /* 写入失败可能留下部分文件，删除后避免被误认为有效抓拍。 */
        QFile::remove(filePath);
        const QString detail = writer.errorString().isEmpty()
                                   ? QStringLiteral("jpeg_write_failed")
                                   : QStringLiteral("jpeg_write_failed: %1").arg(writer.errorString());
        qWarning().noquote()
            << QStringLiteral("[Snapshot] FAILED reason=%1 path=%2")
                   .arg(detail, filePath);
        emit snapshotFailed(detail, filePath);
        return;
    }

    qInfo().noquote()
        << QStringLiteral("[Snapshot] DONE path=%1").arg(filePath);
    emit snapshotSaved(filePath);
}

/*
 * 作为 BlockingQueuedConnection 的队列同步点；该槽执行时，
 * 此前投递到保存线程的任务已经处理完毕。
 */
void SnapshotWorker::flush() {
    /* 保存队列同步点。 */
}
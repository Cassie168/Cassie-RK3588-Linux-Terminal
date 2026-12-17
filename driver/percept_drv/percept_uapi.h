#ifndef TONGWANDOU_PERCEPT_UAPI_H
#define TONGWANDOU_PERCEPT_UAPI_H

/*
 * 触发驱动与用户程序共用的稳定接口。
 * 当前协议只传递一个固定值的单字节事件标记。
 * 
 * 设备加载成功后，对应的用户态设备节点为：/dev/percept_ctrl
 */
#define PERCEPT_DEVICE_NAME "percept_ctrl"
#define PERCEPT_DEVICE_PATH "/dev/" PERCEPT_DEVICE_NAME

/*
 * 当前协议不携带时间戳或计数，read() 成功时返回一个单字节标记。
 * 用户态应同时校验读取长度和标记值，避免把异常数据当成有效触发。
 */
#define PERCEPT_EVENT_VALUE 1U
#define PERCEPT_EVENT_SIZE 1U

#endif /* TONGWANDOU_PERCEPT_UAPI_H */
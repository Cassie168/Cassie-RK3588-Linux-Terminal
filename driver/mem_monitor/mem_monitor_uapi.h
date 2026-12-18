#ifndef TONGWANDOU_MEM_MONITOR_UAPI_H
#define TONGWANDOU_MEM_MONITOR_UAPI_H

/*
 * 内核模块与用户程序共享的内存信息结构体 ABI
 * 所有数值字段使用定宽类型，容量统一以字节表示，避免位数和单位歧义
 */
#include <linux/types.h>

#define ATK_MEM_DEVICE_NAME "atk_mem_monitor"
#define ATK_MEM_DEVICE_PATH "/dev/" ATK_MEM_DEVICE_NAME
#define ATK_MEM_ORDER_COUNT 11U     // 需要统计 Buddy 伙伴系统的 11 个阶，即 order 0～10
#define ATK_MEM_ZONE_CAPACITY 2U    // 当前这个结构体最多保存两个 Zone 的信息(只监控 Node 0 中的两个区域)
#define ATK_MEM_ZONE_NAME_LEN 16U   // 为 Zone 名称预留 16 个字节的存储空间

/*
 * 单个 Zone 的 Buddy 内存快照
 * nr_free[order] 记录该 order 的空闲块数，每块包含 2^order 个页。
 */
struct atk_mem_zone_snapshot {
    /* 当前 Zone 属于哪个 NUMA 节点；当前驱动采集 Node 0 */
    __u32 node_id;
    
    /* 当前存在空闲块的最高 order；没有空闲块时为 -1 */
    __s32 max_order;
    
    /* 保存当前 Zone 的名称 */
    char zone_name[ATK_MEM_ZONE_NAME_LEN];

    /* 这个数组用于记录 Buddy 系统中每一个 order 对应的空闲块数量 */
    __u64 nr_free[ATK_MEM_ORDER_COUNT];
};

/* 完整内存快照 */
struct atk_mem_snapshot {
    /* zones 数组中实际有效的元素个数，即zone */
    __u32 zone_count;

    /* 碎片化指数。数值越大表示最大连续块占空闲 CMA 的比例越低；无空闲 CMA 时为 100。 */
    __u32 cma_frag_index;

    /* CMA 和已采集系统 zone 中最高的非空 Buddy order。 */
    __s32 cma_max_order;    // 只关注 MIGRATE_CMA 类型的最高非空阶
    __s32 system_max_order; // 统计已采集 Zone 中所有迁移类型的最高非空阶

    /* 以下内存容量字段均以字节为单位。 */
    __u64 total_ram;        // 系统总内存
    __u64 available_ram;    // 系统预计可用内存
    __u64 cma_free;         // CMA 空闲内存总量
    __u64 cma_max_block_bytes;  // 观察到的 CMA 最大非空 Buddy 阶对应的空闲块大小
    __u64 system_max_block_bytes;   // 已采集的所有 Zone 中最高的非空 order 对应的空闲块大小

    /* 当前固定容纳 Node 0 的 DMA 与 Normal zone。 */
    struct atk_mem_zone_snapshot zones[ATK_MEM_ZONE_CAPACITY];
};

#endif /* TONGWANDOU_MEM_MONITOR_UAPI_H */
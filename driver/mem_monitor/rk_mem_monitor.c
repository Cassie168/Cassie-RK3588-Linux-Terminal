#include <linux/build_bug.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmstat.h>

#include "mem_monitor_uapi.h"

/*
 * 该字符设备在每次有效读取时即时采集系统内存、Buddy 和 CMA 状态，
 * 不维护后台采样线程，也不缓存上一次结果。
 */
#define CLASS_NAME "atk_mem_class"

static dev_t dev_num;
static struct cdev mem_cdev;
static struct class *mem_class;

/*
 * 在持有 zone 锁期间同时复制各阶空闲块数量，并查找 Buddy 总体与
 * MIGRATE_CMA 的最高非空 order，保证同一个 zone 内的数据来自同一时刻。
 */
static void collect_zone_snapshot(struct zone *zone,
                                  struct atk_mem_zone_snapshot *snapshot,
                                  int *cma_max_order) {
    unsigned long flags;
    int order;

    snapshot->node_id = zone_to_nid(zone);
    snapshot->max_order = -1;
    strscpy(snapshot->zone_name, zone->name, sizeof(snapshot->zone_name));

    /*
     * free_area 与其中的迁移类型链表受 zone->lock 保护
     * 两类统计必须在同一临界区完成，否则最大 order 可能与 nr_free 不对应
     */
    spin_lock_irqsave(&zone->lock, flags);  // 保证当前 Zone 的相关数据在采集期间保持一致

    /* 填充当前 order 下，所有迁移类型的空闲块总数量 */
    for (order = 0; order < MAX_ORDER; ++order)
        snapshot->nr_free[order] = zone->free_area[order].nr_free;

    /* 统计最大非零的order */
    for (order = MAX_ORDER - 1; order >= 0; --order) {
        if (snapshot->nr_free[order] != 0) {
            snapshot->max_order = order;
            break;
        }
    }

#ifdef CONFIG_CMA
    // 查找 CMA 最大空闲块
    for (order = MAX_ORDER - 1; order > *cma_max_order; --order) {
        if (!list_empty(&zone->free_area[order].free_list[MIGRATE_CMA])) {
            *cma_max_order = order;
            break;
        }
    }
#endif
    spin_unlock_irqrestore(&zone->lock, flags);
}

/* 汇总 Node 0 的 DMA、Normal zone，并计算系统与 CMA 的最大连续空闲块 */
static void collect_buddy_snapshot(struct atk_mem_snapshot *snapshot) {
    static const int target_zones[ATK_MEM_ZONE_CAPACITY] = {
        ZONE_DMA,
        ZONE_NORMAL,
    };

    struct pglist_data *pgdat = NODE_DATA(0);   // 获取编号为 0 的内存节点对应的管理结构体指针
    int cma_max_order = -1;
    unsigned int index;

    snapshot->system_max_order = -1;
    snapshot->cma_max_order = -1;

    /*
     * 遍历两个 Zone
     * 将内核真实维护的内存管理结构体 zone 的部分信息
     * 复制到我们自己定义的内存快照结构体 zone_snapshot 中
     */
    for (index = 0; index < ATK_MEM_ZONE_CAPACITY; ++index) {
        struct zone *zone = &pgdat->node_zones[target_zones[index]];
        struct atk_mem_zone_snapshot *zone_snapshot;

        if (!populated_zone(zone))
            continue;

        zone_snapshot = &snapshot->zones[snapshot->zone_count];
        snapshot->zone_count++;

        /* 采集单个 Zone 的数据 */
        collect_zone_snapshot(zone,     // Linux 内核中的真实内存区域
            zone_snapshot,              // 保存采集结果
            &cma_max_order              // 保存目前发现的最高 CMA 阶
        );

        // 取两个有效 Zone 的最大 order
        if (zone_snapshot->max_order > snapshot->system_max_order)
            snapshot->system_max_order = zone_snapshot->max_order;
    }

    snapshot->cma_max_order = cma_max_order;
    /* order 对应 2^order 个连续页。 */
    if (snapshot->system_max_order >= 0)
        snapshot->system_max_block_bytes =
            (u64)PAGE_SIZE << snapshot->system_max_order;
    if (snapshot->cma_max_order >= 0)
        snapshot->cma_max_block_bytes =
            (u64)PAGE_SIZE << snapshot->cma_max_order;
}

/*
 * 以最大 CMA 空闲块占总 CMA 空闲量的比例估算碎片化程度。
 * 该指数描述 CMA 空闲页在 Buddy 链表中的分散趋势；实际分配还受申请时状态影响。
 */
static u32 calculate_cma_frag_index(u64 cma_free_bytes,
                                    u64 max_block_bytes) {
    if (cma_free_bytes == 0 || max_block_bytes == 0)
        return 100;
    if (max_block_bytes >= cma_free_bytes)
        return 0;

    return (u32)div64_u64(
        (cma_free_bytes - max_block_bytes) * 100, 
        cma_free_bytes);
}

/* 采集系统内存信息 */
static void collect_memory_snapshot(struct atk_mem_snapshot *snapshot) {
    struct sysinfo si;

    memset(snapshot, 0, sizeof(*snapshot));

    /* 内核会将当前系统的内存统计信息填进 si */
    si_meminfo(&si);

    snapshot->total_ram = (u64)si.totalram * si.mem_unit;
    snapshot->available_ram = (u64)si_mem_available() * si.mem_unit;    // 系统可用内存

// 条件编译
#ifdef CONFIG_CMA
    snapshot->cma_free =
        (u64)global_zone_page_state(NR_FREE_CMA_PAGES) * PAGE_SIZE;     // 获取全局统计中的 CMA 空闲物理页数量
#endif

    collect_buddy_snapshot(snapshot);
    snapshot->cma_frag_index =
        calculate_cma_frag_index(snapshot->cma_free,
                                 snapshot->cma_max_block_bytes);
}

/*
 * 每次从偏移 0 读取时生成一份新快照；完整读取后推进文件偏移
 * 使同一轮文件读取不会重复采样
 */
static ssize_t mem_read(struct file *file, char __user *buffer,
                        size_t len, loff_t *offset) {
    struct atk_mem_snapshot snapshot;

    /* 一次读取必须容纳完整快照，不支持截断返回。 */
    if (len < sizeof(snapshot))
        return -EINVAL;

    /* 每当文件偏移量为 0 时，才允许生成一份新的内存快照 */
    if (*offset != 0)
        return 0;

    collect_memory_snapshot(&snapshot);
    if (copy_to_user(buffer, &snapshot, sizeof(snapshot)) != 0)
        return -EFAULT;

    *offset += sizeof(snapshot);
    return sizeof(snapshot);
}

static const struct file_operations mem_fops = {
    .owner = THIS_MODULE,
    .read = mem_read,
    .llseek = default_llseek,
};

/* 注册内存快照字符设备，并检查目标内核的 Buddy order 数量。 */
static int __init rk_mem_monitor_init(void) {
    struct device *device;
    int ret;

    /* 如果当前内核的 Buddy 阶数和我们定义的数组长度不一致，这行代码就会让编译直接报错 */
    BUILD_BUG_ON(MAX_ORDER != ATK_MEM_ORDER_COUNT);

    /* 字符设备号、cdev、class、device 按依赖顺序逐层建立。 */
    ret = alloc_chrdev_region(&dev_num, 0, 1, ATK_MEM_DEVICE_NAME);
    if (ret < 0)
        return ret;

    cdev_init(&mem_cdev, &mem_fops);
    ret = cdev_add(&mem_cdev, dev_num, 1);
    if (ret < 0)
        goto fail_unregister_region;

    mem_class = class_create(THIS_MODULE, CLASS_NAME);
    if (IS_ERR(mem_class)) {
        ret = PTR_ERR(mem_class);
        goto fail_cdev_del;
    }

    device = device_create(mem_class, NULL, dev_num, NULL,
                           ATK_MEM_DEVICE_NAME);
    if (IS_ERR(device)) {
        ret = PTR_ERR(device);
        goto fail_class_destroy;
    }

    pr_info("ATK_RK3588: memory monitor loaded, snapshot size: %zu B\n",
            sizeof(struct atk_mem_snapshot));
    return 0;

fail_class_destroy:
    class_destroy(mem_class);
fail_cdev_del:
    cdev_del(&mem_cdev);
fail_unregister_region:
    unregister_chrdev_region(dev_num, 1);
    return ret;
}

/* 按注册顺序的逆序注销设备节点、类、cdev 和设备号。 */
static void __exit rk_mem_monitor_exit(void) {
    device_destroy(mem_class, dev_num);
    class_destroy(mem_class);
    cdev_del(&mem_cdev);
    unregister_chrdev_region(dev_num, 1);
    pr_info("ATK_RK3588: memory monitor unloaded\n");
}

module_init(rk_mem_monitor_init);
module_exit(rk_mem_monitor_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tongwandou");
MODULE_DESCRIPTION("RK3588 system memory, Buddy and CMA monitor");
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "mem_monitor_uapi.h"

/* 输出单个 zone 的最大 Buddy order 及各阶空闲块数量。 */
static void print_zone_snapshot(const struct atk_mem_zone_snapshot *zone) {
    unsigned int order;

    /* nr_free 的单位是块；每个块包含 2^order 个连续页。 */
    printf("\n[Node %" PRIu32 " Zone %s]\n",
           zone->node_id, zone->zone_name);
    printf("  Max Buddy order: %" PRId32 "\n", zone->max_order);
    printf("  Free blocks:");
    for (order = 0; order < ATK_MEM_ORDER_COUNT; ++order)
        printf(" order%u=%" PRIu64, order, zone->nr_free[order]);
    putchar('\n');
}

/* 读取一次内核快照，随后按系统内存、Buddy 和 CMA 分类输出。 */
int main(void) {
    struct atk_mem_snapshot snapshot;
    const double bytes_per_mib = 1024.0 * 1024.0;
    ssize_t bytes_read;
    unsigned int index;
    int fd;

    /* read() 会触发驱动即时生成一份快照。 */
    fd = open(ATK_MEM_DEVICE_PATH, O_RDONLY);
    if (fd < 0) {
        perror("open memory monitor");
        return 1;
    }

    bytes_read = read(fd, &snapshot, sizeof(snapshot));
    if (bytes_read < 0) {
        perror("read memory snapshot");
        close(fd);
        return 1;
    }
    close(fd);

    /* 快照必须完整读取，避免输出未初始化的数据。 */
    if (bytes_read != (ssize_t)sizeof(snapshot)) {
        fprintf(stderr, "memory snapshot size mismatch: expected %zu, got %zd\n",
                sizeof(snapshot), bytes_read);
        return 1;
    }
    /* 系统内存字段直接取自快照，显示时将字节换算为 MiB。 */
    printf("[System Memory]\n");
    printf("  Total:     %8.2f MiB\n", snapshot.total_ram / bytes_per_mib);
    printf("  Available: %8.2f MiB\n", snapshot.available_ram / bytes_per_mib);

    /* system_max_order 是所有已采集 zone 的最大值，详细分布仍按 zone 输出。 */
    printf("\n[Buddy Continuity]\n");
    printf("  System max order: %" PRId32 "\n", snapshot.system_max_order);
    printf("  System max block: %8.2f MiB\n",
           snapshot.system_max_block_bytes / bytes_per_mib);
    for (index = 0; index < snapshot.zone_count; ++index)
        print_zone_snapshot(&snapshot.zones[index]);

    /* CMA 指标记录当前空闲量和 Buddy 连续性，供观察内存状态使用。 */
    printf("\n[CMA Advanced Information]\n");
    printf("  CMA free:            %8.2f MiB\n",
           snapshot.cma_free / bytes_per_mib);
    printf("  CMA max Buddy order: %" PRId32 "\n", snapshot.cma_max_order);
    printf("  CMA max Buddy block: %8.2f MiB\n",
           snapshot.cma_max_block_bytes / bytes_per_mib);
    printf("  CMA fragmentation:   %" PRIu32 "%%\n",
           snapshot.cma_frag_index);

    return 0;
}
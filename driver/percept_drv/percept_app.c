#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "percept_uapi.h"

/*
 * 示例程序将驱动事件和退出信号都转换为可由 poll() 等待的文件描述符
 * 主循环在同一个等待点处理触发与退出。
 */
/* 关闭有效文件描述符，并保留关闭失败信息供主流程决定退出状态 */
static int close_checked(int fd, const char *name) {
    if (fd < 0)
        return 0;

    if (close(fd) == 0)
        return 0;

    fprintf(stderr, "close %s failed: %s\n", name, strerror(errno));
    return -1;
}

/* 使用 poll() 同时等待触发事件和进程终止信号。 */
int main(void) {
    struct pollfd fds[2];
    sigset_t signal_mask;   // 保存需要处理的信号集合
    unsigned long event_count = 0;
    int device_fd = -1;
    int signal_fd = -1;     // 退出信号的文件描述符
    int exit_status = 1;

    (void)setvbuf(stdout, NULL, _IOLBF, 0);

    /*清空信号集合 设置两个需要监听的信号 */
    if (sigemptyset(&signal_mask) == -1 ||
        sigaddset(&signal_mask, SIGINT) == -1 ||
        sigaddset(&signal_mask, SIGTERM) == -1) {
        fprintf(stderr, "prepare signal mask failed: %s\n", strerror(errno));
        goto out;
    }

    /*
     * 正常情况下，按下 Ctrl+C，程序会按照默认行为直接终止
     * 这里先阻塞这两个信号，让它们保持待处理状态，后续通过 signalfd 统一接收
     */
    if (sigprocmask(SIG_BLOCK, &signal_mask, NULL) == -1) {
        fprintf(stderr, "block signals failed: %s\n", strerror(errno));
        goto out;
    }

    // 创建信号文件描述符
    signal_fd = signalfd(-1, &signal_mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd == -1) {
        fprintf(stderr, "create signalfd failed: %s\n", strerror(errno));
        goto out;
    }

    device_fd = open(PERCEPT_DEVICE_PATH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (device_fd == -1) {
        fprintf(stderr, "open %s failed: %s\n",
                PERCEPT_DEVICE_PATH, strerror(errno));
        goto out;
    }

    fds[0].fd = device_fd;
    fds[0].events = POLLIN;     // POLLIN 表示关注可读事件
    fds[1].fd = signal_fd;
    fds[1].events = POLLIN;

    /* 两个描述符均为非阻塞模式，poll() 返回后仍需处理就绪状态变化。 */
    printf("Waiting for trigger events from %s; press Ctrl-C to stop.\n",
           PERCEPT_DEVICE_PATH);

    for (;;) {
        int poll_result;

        fds[0].revents = 0;
        fds[1].revents = 0;

        poll_result = poll(fds, 2, -1);
        if (poll_result == -1) {
            if (errno == EINTR)
                continue;

            fprintf(stderr, "poll failed: %s\n", strerror(errno));
            goto out;
        }

        /* 处理退出的信号 */
        if (fds[1].revents & POLLIN) {
            struct signalfd_siginfo signal_info;
            ssize_t bytes_read;

            /* signalfd_siginfo 必须完整读取，短读视为接口异常。 */
            do {
                bytes_read = read(signal_fd, &signal_info,
                                  sizeof(signal_info));
            } while (bytes_read == -1 && errno == EINTR);

            if (bytes_read == (ssize_t)sizeof(signal_info)) {
                printf("Received signal %u, exiting.\n",
                       signal_info.ssi_signo);
                exit_status = 0;
                goto out;
            }

            if (bytes_read == -1 &&
                (errno == EAGAIN || errno == EWOULDBLOCK)) {
                /* 允许处理就绪状态已失效的情况，直接继续等待即可。 */
            } else if (bytes_read == -1) {
                fprintf(stderr, "read signalfd failed: %s\n",
                        strerror(errno));
                goto out;
            } else {
                fprintf(stderr,
                        "short read from signalfd: %zd of %zu bytes\n",
                        bytes_read, sizeof(signal_info));
                goto out;
            }
        }

        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "signalfd became unavailable (revents=0x%x)\n",
                    fds[1].revents);
            goto out;
        }

        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "%s became unavailable (revents=0x%x)\n",
                    PERCEPT_DEVICE_PATH, fds[0].revents);
            goto out;
        }

        if (fds[0].revents & POLLIN) {
            uint8_t event;
            ssize_t bytes_read;

            /* 驱动协议规定每次只消费一个单字节事件。 */
            do {
                bytes_read = read(device_fd, &event, PERCEPT_EVENT_SIZE);
            } while (bytes_read == -1 && errno == EINTR);

            if (bytes_read == (ssize_t)PERCEPT_EVENT_SIZE) {    // 检查读取长度是否为 1 字节
                if (event != (uint8_t)PERCEPT_EVENT_VALUE) {    // 检查读取到的数值是否为 1
                    fprintf(stderr,
                            "invalid trigger event value: %u\n",
                            (unsigned int)event);
                    goto out;
                }

                event_count++;
                printf("[Trigger] event=%lu\n", event_count);
                continue;
            }

            /* 就绪状态可能在 read() 前失效，EAGAIN 不属于致命错误。 */
            if (bytes_read == -1 &&
                (errno == EAGAIN || errno == EWOULDBLOCK))
                continue;

            if (bytes_read == -1) {
                fprintf(stderr, "read %s failed: %s\n",
                        PERCEPT_DEVICE_PATH, strerror(errno));
                goto out;
            }

            if (bytes_read == 0) {
                fprintf(stderr, "%s reached end of stream\n",
                        PERCEPT_DEVICE_PATH);
            } else {
                fprintf(stderr,
                        "short read from %s: %zd of %u bytes\n",
                        PERCEPT_DEVICE_PATH, bytes_read,
                        PERCEPT_EVENT_SIZE);
            }
            goto out;
        }
    }

out:
    /* 两个关闭操作都执行，任一失败都会反映到进程退出码。 */
    if (close_checked(device_fd, PERCEPT_DEVICE_PATH) == -1)
        exit_status = 1;
    if (close_checked(signal_fd, "signalfd") == -1)
        exit_status = 1;

    return exit_status;
}
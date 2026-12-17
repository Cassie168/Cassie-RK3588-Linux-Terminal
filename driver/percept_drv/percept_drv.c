#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "percept_uapi.h"

/*
 * 低有效 GPIO 的下降沿形成用户态事件，上升沿启动释放消抖。
 * 驱动以单消费者字符设备向 PerceptWorker 提供阻塞 read()/poll() 接口。
 */
#define DRIVER_NAME "percept_drv"
#define CLASS_NAME "percept_class"

/*
 * 当前开发板只有一个 GPIO 触发节点。字符设备仅允许一个读取者打开，
 * 由 PerceptWorker 读取驱动事件，再通过 Qt 信号将触发通知交给应用层。
 */
struct percept_dev {
    /* 字符设备资源：字符设备号、cdev、设备类和 /dev 设备节点。 */
    dev_t devid;
    struct cdev cdev;
    struct class *class;
    struct device *device;

    /* 由设备树 percept-gpio 属性解析得到的 GPIO 号和中断号。 */
    int gpio_num;
    int irq_num;

    /*
     * state_lock 保护 armed 和 event_pending；
     * read_lock 串行化可能来自同一进程不同线程的 read()。
     */
    spinlock_t state_lock;
    struct mutex read_lock;
    wait_queue_head_t read_wait;
    struct delayed_work rearm_work;

    /* 记录设备是否已经被读取者打开，第二个读取者打开时返回 -EBUSY */
    atomic_t opened;

    /* armed=true 表示下一个下降沿可以产生新事件 */
    bool armed;

    /* event_pending=true 表示存在一个尚未被用户态读取的事件。 */
    bool event_pending;
};

/* 输入恢复高电平后，需要稳定多久才允许下一次触发。 */
static unsigned int debounce_ms = 50;
module_param(debounce_ms, uint, 0644);
MODULE_PARM_DESC(debounce_ms,
                 "stable-high time before accepting the next trigger (ms)");

/* 2. GPIO 中断和释放消抖 */
/* 延迟消抖工作函数 */
static void percept_rearm_work(struct work_struct *work) {
    struct percept_dev *dev =
        container_of(to_delayed_work(work), struct percept_dev, rearm_work);
    unsigned long flags;

    /* 延迟结束后仍然是低电平，说明 GPIO 尚未稳定释放。 */
    if (gpio_get_value(dev->gpio_num) == 0)
        return;

    spin_lock_irqsave(&dev->state_lock, flags);
    if (!dev->armed)
        dev->armed = true;
    spin_unlock_irqrestore(&dev->state_lock, flags);
}

/* GPIO 中断处理函数 */
static irqreturn_t percept_irq_handler(int irq, void *dev_id) {
    struct percept_dev *dev = dev_id;
    unsigned long flags;
    bool notify_reader = false;     // 是否需要唤醒读取者
    bool schedule_rearm = false;    // 是否需要启动释放消抖
    int level;

    (void)irq;

    level = gpio_get_value(dev->gpio_num);

    // 自旋锁
    spin_lock_irqsave(&dev->state_lock, flags); 

    if (level == 0) {
        /*
         * GPIO 下降沿表示发生触发。
         * 只有 armed=true 时才生成新事件，避免同一次接地
         * 过程中的抖动被重复上报。
         */
        if (dev->armed) {
            dev->armed = false; // 防止后续重复触发
            /*
             * event_pending 是单槽事件，不累计未读取期间的重复下降沿；
             * armed=false 同时阻止同一次低电平抖动再次写入该槽。
             */
            WRITE_ONCE(dev->event_pending, true);   // 记录当前存在一个尚未被用户态读取的事件
            notify_reader = true;
        }
    } else if (!dev->armed) {
        /*
         * GPIO 上升沿表示触发已经释放。
         * 上升沿启动释放消抖，稳定后重新接收下降沿。
         */
        schedule_rearm = true;
    }
    spin_unlock_irqrestore(&dev->state_lock, flags);

    /*
     * 延迟工作调度和等待队列唤醒放在自旋锁外执行，
     * 避免不必要地延长临界区。
     */
    if (schedule_rearm) {
        /* 新的上升沿会重置延迟，高电平持续达到窗口后重新 armed。 */
        mod_delayed_work(system_wq, &dev->rearm_work,
                         msecs_to_jiffies(READ_ONCE(debounce_ms)));
    }

    if (notify_reader)
        wake_up_interruptible_poll(&dev->read_wait,
                                   EPOLLIN | EPOLLRDNORM);

    return IRQ_HANDLED;
}

/* 3. 字符设备操作函数。 */
static int percept_open(struct inode *inode, struct file *filp) {
    /* TODO：步骤 2.6 填写 */
    return 0;
}

static ssize_t percept_read(struct file *filp,
                            char __user *buf,
                            size_t count,
                            loff_t *offset) {
    /* TODO：步骤 2.6 填写 */
    return 0;
}

static __poll_t percept_poll(struct file *filp, poll_table *wait) {
    /* TODO：步骤 2.6 填写 */
    return 0;
}

static int percept_release(struct inode *inode, struct file *filp) {
    /* TODO：步骤 2.6 填写 */
    return 0;
}

static const struct file_operations percept_fops = {
    .owner = THIS_MODULE,
    .open = percept_open,
    .read = percept_read,
    .poll = percept_poll,
    .release = percept_release,
    .llseek = no_llseek,
};

/* 4. platform_driver 生命周期。 */
static int percept_probe(struct platform_device *pdev) {
    /* TODO：步骤 2.7 申请硬件和字符设备资源 */
    return 0;
}

static int percept_remove(struct platform_device *pdev) {
    /* TODO：步骤 2.8 反向释放资源 */
    return 0;
}

/* 5. 设备树匹配和模块注册。 */
static const struct of_device_id percept_of_match[] = {
    { .compatible = "atk,percept-trigger" },
    {}
};

static struct platform_driver percept_driver = {
    .probe = percept_probe,
    .remove = percept_remove,
    .driver = {
        .name = "percept_drv",
        .of_match_table = percept_of_match,
    },
};

module_platform_driver(percept_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tongwandou");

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
    bool notify_reader = false;  // 是否需要唤醒读取者
    bool schedule_rearm = false; // 是否需要启动释放消抖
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
            WRITE_ONCE(dev->event_pending, true); // 记录当前存在一个尚未被用户态读取的事件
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
/*
 * 设备只允许一个读取者打开
 */
static int percept_open(struct inode *inode, struct file *filp) {
    struct percept_dev *dev = container_of(inode->i_cdev, struct percept_dev, cdev);
    int ret;

    /*
     * opened 由 0 修改为 1 表示成功占用设备
     * 原值非 0 表示设备已经被其他读取者打开
     */
    if (atomic_cmpxchg(&dev->opened, 0, 1) != 0) // CAS 操作
        return -EBUSY;

    filp->private_data = dev;

    /* 当前设备不支持文件偏移和 seek 操作*/
    ret = nonseekable_open(inode, filp);
    if (ret) {
        filp->private_data = NULL;
        atomic_set(&dev->opened, 0);
    }
    return ret;
}

/*
 * 每次成功读取返回一个单字节事件标记。
 * 没有事件时，阻塞打开的进程在等待队列中休眠；非阻塞读取则返回 -EAGAIN。
 */
static ssize_t percept_read(struct file *filp, char __user *buf, size_t count,
                            loff_t *offset) {
    struct percept_dev *dev = filp->private_data;
    unsigned long flags;
    u8 event = PERCEPT_EVENT_VALUE;
    int ret;

    (void)offset;

    /* 用户缓冲区至少要能够保存一个完整事件。 */
    if (count < PERCEPT_EVENT_SIZE)
        return -EINVAL;

    /*
     * 一个进程可以拥有多个线程，多个线程可以共享同一个文件描述符
     * 所以即使前面规定了只能打开一次设备，这里依旧需要互斥锁
     */
    ret = mutex_lock_interruptible(&dev->read_lock);
    if (ret)
        return ret;

    for (;;) {
        spin_lock_irqsave(&dev->state_lock, flags);
        if (dev->event_pending) {
            // 如果存在未读取的事件，就释放自旋锁，跳出循环，准备将事件传递给用户态
            spin_unlock_irqrestore(&dev->state_lock, flags);
            break;
        }
        spin_unlock_irqrestore(&dev->state_lock, flags);

        /*
         * 非阻塞方式打开设备时，没有事件就立即返回。
         * 用户程序可以先通过 poll() 等待设备可读。
         */
        if (filp->f_flags & O_NONBLOCK) {
            ret = -EAGAIN;
            goto out_unlock;
        }

        /*
         * 阻塞读取在等待队列中休眠。
         * GPIO 中断产生事件时，进程会被唤醒。
         *
         * 当条件不满足时，让当前线程进入等待队列休眠，直到条件满足或者收到可中断等待的信号
         */
        ret = wait_event_interruptible(dev->read_wait, READ_ONCE(dev->event_pending));
        if (ret)
            goto out_unlock;
    }

    /*
     * 只有复制成功后才消费事件
     * 复制失败时保留 event_pending，用户程序可以重新读取。
     */
    if (copy_to_user(buf, &event, PERCEPT_EVENT_SIZE)) {
        ret = -EFAULT;
        goto out_unlock;
    }

    //  清除已消费的事件
    spin_lock_irqsave(&dev->state_lock, flags);
    WRITE_ONCE(dev->event_pending, false);
    spin_unlock_irqrestore(&dev->state_lock, flags);

    /* 字符设备协议每次 read() 返回一个事件。 */
    ret = PERCEPT_EVENT_SIZE;

out_unlock:
    mutex_unlock(&dev->read_lock);
    return ret;
}

/* 向用户态报告事件可读。 */
static __poll_t percept_poll(struct file *filp, poll_table *wait) {
    struct percept_dev *dev = filp->private_data;
    __poll_t mask = 0;

    /*
     * 将当前进程加入驱动等待队列
     * GPIO 中断调用 wake_up_interruptible_poll() 后
     * 正在执行 poll() 的用户进程会被唤醒
     */
    poll_wait(filp, &dev->read_wait, wait); // 只负责登记等待关系，真正让线程进入休眠的操作由 Linux 内核的 poll 框架完成。

    if (READ_ONCE(dev->event_pending))
        mask |= EPOLLIN | EPOLLRDNORM;

    return mask;
}

/* 关闭设备并释放单消费者标志 */
static int percept_release(struct inode *inode, struct file *filp) {
    struct percept_dev *dev = filp->private_data;

    (void)inode;

    if (dev) {
        atomic_set(&dev->opened, 0);
        filp->private_data = NULL;
    }

    return 0;
}

/* 注册字符设备操作函数。 */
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
    struct percept_dev *dev;
    int initial_level;
    int ret;

    /* 1. 分配并初始化设备私有数据。 */
    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    spin_lock_init(&dev->state_lock);
    mutex_init(&dev->read_lock);
    init_waitqueue_head(&dev->read_wait);
    INIT_DELAYED_WORK(&dev->rearm_work, percept_rearm_work);
    atomic_set(&dev->opened, 0);

    /* 2. 解析 percept-gpio，并将引脚配置为输入。 */
    dev->gpio_num = of_get_named_gpio(pdev->dev.of_node, "percept-gpio", 0);
    if (dev->gpio_num < 0) {
        ret = dev->gpio_num;
        dev_err(&pdev->dev, "failed to get percept-gpio: %d\n", ret);
        goto free_dev;
    }

    ret = gpio_request(dev->gpio_num, "percept-gpio");
    if (ret) {
        dev_err(&pdev->dev, "failed to request GPIO %d: %d\n",
                dev->gpio_num, ret);
        goto free_dev;
    }

    ret = gpio_direction_input(dev->gpio_num);
    if (ret) {
        dev_err(&pdev->dev, "failed to configure GPIO %d as input: %d\n",
                dev->gpio_num, ret);
        goto free_gpio;
    }

    /*
     * 根据驱动加载时的 GPIO 电平设置初始状态。
     * 高电平表示引脚已经释放，可以接收下一次接地触发。
     */
    initial_level = gpio_get_value(dev->gpio_num);
    /* 加载时若引脚已经为低，不把现有电平误报为一次新下降沿。 */
    dev->armed = initial_level != 0;

    dev->irq_num = gpio_to_irq(dev->gpio_num);
    if (dev->irq_num < 0) {
        ret = dev->irq_num;
        dev_err(&pdev->dev, "failed to map GPIO %d to IRQ: %d\n",
                dev->gpio_num, ret);
        goto free_gpio;
    }

    /*
     * 3. 注册 GPIO 中断。
     * 同时监听下降沿和上升沿：
     * 下降沿产生触发事件，上升沿启动释放消抖。
     */
    ret = request_irq(dev->irq_num, percept_irq_handler,
                      IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
                      DRIVER_NAME, dev);
    if (ret) {
        dev_err(&pdev->dev, "failed to request IRQ %d: %d\n",
                dev->irq_num, ret);
        goto free_gpio;
    }

    /* 4. 注册字符设备号和 cdev。 */
    ret = alloc_chrdev_region(&dev->devid, 0, 1, DRIVER_NAME);
    if (ret) {
        dev_err(&pdev->dev, "failed to allocate device number: %d\n", ret);
        goto free_irq;
    }

    cdev_init(&dev->cdev, &percept_fops);
    dev->cdev.owner = THIS_MODULE;
    ret = cdev_add(&dev->cdev, dev->devid, 1);
    if (ret) {
        dev_err(&pdev->dev, "failed to add cdev: %d\n", ret);
        goto unregister_devid;
    }

    /* 5. 创建设备类和 /dev/percept_ctrl 节点。 */
    dev->class = class_create(THIS_MODULE, CLASS_NAME);
    if (IS_ERR(dev->class)) {
        ret = PTR_ERR(dev->class);
        dev->class = NULL;
        dev_err(&pdev->dev, "failed to create device class: %d\n", ret);
        goto del_cdev;
    }

    dev->device = device_create(dev->class, &pdev->dev, dev->devid, dev,
                                PERCEPT_DEVICE_NAME);
    if (IS_ERR(dev->device)) {
        ret = PTR_ERR(dev->device);
        dev->device = NULL;
        dev_err(&pdev->dev, "failed to create device node: %d\n", ret);
        goto destroy_class;
    }

    /*
     * 6. 保存设备私有数据，remove() 通过 platform_get_drvdata()
     * 重新取得这个对象。
     */
    platform_set_drvdata(pdev, dev);
    dev_info(&pdev->dev,
             "ready: /dev/%s gpio=%d irq=%d debounce_ms=%u armed=%u\n",
             PERCEPT_DEVICE_NAME, dev->gpio_num, dev->irq_num,
             READ_ONCE(debounce_ms), READ_ONCE(dev->armed));
    return 0;

destroy_class:
    /* 以下标签严格按已成功申请资源的逆序展开。 */
    class_destroy(dev->class);
del_cdev:
    cdev_del(&dev->cdev);
unregister_devid:
    unregister_chrdev_region(dev->devid, 1);
free_irq:
    free_irq(dev->irq_num, dev);
    cancel_delayed_work_sync(&dev->rearm_work);
free_gpio:
    gpio_free(dev->gpio_num);
free_dev:
    kfree(dev);
    return ret;
}

/* 撤销用户态入口，停止中断和延迟工作，再释放设备资源。 */
static int percept_remove(struct platform_device *pdev) {
    struct percept_dev *dev = platform_get_drvdata(pdev);

    if (!dev)
        return 0;

    /*
     * 删除设备节点和字符设备，阻止用户态继续通过
     * /dev/percept_ctrl 打开该设备。
     */
    device_destroy(dev->class, dev->devid);
    cdev_del(&dev->cdev);

    /*
     * 先释放 IRQ，确保中断处理函数不会继续运行，
     * 再取消尚未执行或正在执行的释放消抖工作。
     */
    free_irq(dev->irq_num, dev);
    cancel_delayed_work_sync(&dev->rearm_work);
    gpio_free(dev->gpio_num);

    /* 释放剩余的字符设备资源。 */
    class_destroy(dev->class);
    unregister_chrdev_region(dev->devid, 1);

    platform_set_drvdata(pdev, NULL);

    dev_info(&pdev->dev, "removed\n");

    kfree(dev);
    return 0;
}

/* 5. 设备树匹配和模块注册。 */
static const struct of_device_id percept_of_match[] = {
    { .compatible = "atk,percept-trigger" },
    {}
};
MODULE_DEVICE_TABLE(of, percept_of_match);

static struct platform_driver percept_driver = {
    .probe = percept_probe,
    .remove = percept_remove,
    .driver = {
        .name = DRIVER_NAME,
        .of_match_table = percept_of_match,
    },
};
module_platform_driver(percept_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("wmk");
MODULE_DESCRIPTION("Debounced active-low GPIO trigger driver");
MODULE_VERSION("1.0.0");
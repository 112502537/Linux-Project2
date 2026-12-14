#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/syscalls.h>
#include <linux/wait.h>
// Wait Queue 機制
#include <linux/atomic.h>
#include <linux/sched.h>
// Process / Thread 排程及 task_struct
#include <linux/sched/task_stack.h>
// 取得 Thread Kernel Stack 資訊
#include <linux/mm.h>
#include <linux/uaccess.h>
// Kernel Space 與 User Space 之間的資料傳輸
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/pid.h>

#include "my_queue_stats.h"

#define MY_WAIT_QUEUE_COUNT 3
// 建立3個wait queue

/*
 * Each queue has:
 *   wq          : kernel wait queue，Wait Queue Head，負責管理正在等待某個事件發生的 Thread
 *   event_seq   : sequence number, incremented on every clean
 *   active      : number of currently waiting/in-progress enter calls
 *   broadcasts  : number of successful clean calls
 */
struct my_wait_queue {
    wait_queue_head_t wq;
    atomic64_t event_seq;
    atomic_t active;
    atomic_t broadcasts;
};

static struct my_wait_queue my_queues[MY_WAIT_QUEUE_COUNT];

/* Global statistics
多個 Thread 可能同時呼叫系統呼叫，若直接使用一般變數進行 ++ 或 --，可能產生 Race Condition。
Atomic Operation 可以保證單次原子操作不會因為多個 CPU 同時修改而互相覆蓋。
*/
static atomic64_t global_wait_attempts = ATOMIC64_INIT(0);//所有有效的 enter_wait_queue() 呼叫次數
static atomic64_t global_waiter_returns = ATOMIC64_INIT(0);//所有有效的 enter_wait_queue() 返回次數
static atomic64_t global_wake_calls = ATOMIC64_INIT(0);//所有成功的 clean_wait_queue() 呼叫次數
static atomic_t global_active_waiters = ATOMIC_INIT(0);//所有 Queue 中目前正在等待流程的 Thread 數量


/*
 * Convert queue_id (1, 2, 3) into array index (0, 1, 2).
 * Invalid IDs must not modify any statistics.
 */
static int my_get_queue_index(int queue_id)
{
    if (queue_id < 1 || queue_id > MY_WAIT_QUEUE_COUNT)
        return -EINVAL;

    return queue_id - 1;
}


/*
 * enter_wait_queue(queue_id)
 *
 * 1. Validate queue ID.
 * 2. Snapshot the current event sequence.
 * 3. Register this task as an active waiter.
 * 4. Sleep until event_seq changes.
 * 5. Unregister the waiter and update return statistics.
 *
 * wait_event_interruptible() handles sleeping and rechecking
 * the condition after wakeups.
 */
SYSCALL_DEFINE1(enter_wait_queue, int, queue_id)
{
    int index;
    int ret;
    s64 old_seq;

    // 檢查queue_id是否合規(1~3)
    index = my_get_queue_index(queue_id);
    if (index < 0)
        return index;

    // 紀錄等待呼叫次數
    atomic64_inc(&global_wait_attempts);

    // thread紀錄目前event_seq，以此方便後續確認是否有clean事件
    old_seq = atomic64_read(&my_queues[index].event_seq);

    // 增加Queue 的等待者數量
    // 增加全域等待者數量
    atomic_inc(&my_queues[index].active);
    atomic_inc(&global_active_waiters);

    // 當條件成立時，讓 Thread 執行；反之，進入睡眠
    ret = wait_event_interruptible(
        my_queues[index].wq,
        atomic64_read(&my_queues[index].event_seq) != old_seq
    );

    /* Always clean up counters, including signal interruption. */
    atomic_dec(&my_queues[index].active);
    atomic_dec(&global_active_waiters);

    /* Count every valid enter syscall return. */
    atomic64_inc(&global_waiter_returns);

    return ret;
}


/*
 * clean_wait_queue(queue_id)
 *
 * Increment the queue's event sequence first, then wake all waiters.
 * Every successful clean is counted, even if no waiter is sleeping.
 */
SYSCALL_DEFINE1(clean_wait_queue, int, queue_id)
{
    int index;

    index = my_get_queue_index(queue_id);
    if (index < 0)
        return index;

    atomic64_inc(&my_queues[index].event_seq);

    /* Count this successful broadcast. */
    atomic_inc(&my_queues[index].broadcasts);
    atomic64_inc(&global_wake_calls);

    // wake_up_all負責叫醒queue內的所有thread
    // wait_event_interruptible會再次檢查條件確認可以甦醒
    wake_up_all(&my_queues[index].wq);

    return 0;
}


/*
 * get_wait_queue_stats(user_stats)
 *
 * Copy the current statistics to userspace.
 */
SYSCALL_DEFINE1(get_wait_queue_stats,
                struct my_queue_stats __user *, user_stats)
{
    struct my_queue_stats stats;
    int i;
    int active;
    int total_active = 0;

    if (user_stats == NULL)
        return -EINVAL;

    // 初始化統計結構
    memset(&stats, 0, sizeof(stats));


    stats.version = MY_QUEUE_STATS_VERSION;
    stats.size = sizeof(stats);

    // 取得目前 Thread 的 PID
    stats.tid = task_pid_vnr(current);// PID這裡代表TID
    stats.tgid = task_tgid_vnr(current);// Thread Group ID，通常是整個 Process 的 PID

    stats.wait_attempts = atomic64_read(&global_wait_attempts);

    stats.waiter_returns = atomic64_read(&global_waiter_returns);

    stats.wake_calls = atomic64_read(&global_wake_calls);

    // 讀取三個 Queue 的統計資料
    for (i = 0; i < MY_WAIT_QUEUE_COUNT; i++) {
        active = atomic_read(&my_queues[i].active);

        // 防禦性處理，警告異常
        if (active < 0) {
            pr_warn_once(
                "my_wait_queue: negative active count on queue %d\n",
                i + 1
            );
            active = 0;
        }

        stats.q_active[i] = (__u32)active;

        // 每個 Queue 被 clean 的次數
        stats.q_woken_broadcast[i] = (__u32)atomic_read(&my_queues[i].broadcasts);

        stats.q_event_seq[i] = (__u64)atomic64_read(&my_queues[i].event_seq);

        // 把三個queue的active樹加總
        total_active += active;
    }

    if (total_active < 0) total_active = 0;

    stats.active_waiters = (__u64)total_active;

    /*
    因為 Kernel Space 和 User Space 是不同的記憶體存取環境。
    Kernel 不能隨意將 User Space 指標當成一般 Kernel 指標來使用。
    用copy_to_user將 Kernel Space 的資料複製到 User Space。
    */
    if (copy_to_user(user_stats, &stats, sizeof(stats)))
        return -EFAULT;

    return 0;
}


/*
 * my_get_thread_kernel_info(user_buf)
 *
 * Return information about the calling task:
 *   pid                         : TID
 *   tgid                        : process ID
 *   process_descriptor_address  : task_struct address
 *   kernel_mode_stack_address   : kernel stack base address
 *   pgd_table_address           : process page global directory address
 */
SYSCALL_DEFINE1(my_get_thread_kernel_info, void __user *, user_buf)
{
    struct my_thread_info_record info;
    struct mm_struct *mm;

    if (user_buf == NULL)
        return -EINVAL;

    memset(&info, 0, sizeof(info));

    info.pid = (unsigned long)task_pid_vnr(current);
    info.tgid = (unsigned long)task_tgid_vnr(current);

    // Linux Kernel 使用 task_struct 來描述每個 Process / Thread
    info.process_descriptor_address = (void *)current;

    /*
    Linux Kernel 為每個 Thread 配置 Kernel Stack。
    當 Thread 從 User Mode 進入 Kernel Mode 時，Kernel 會使用該 Thread 的 Kernel Stack 來處理核心執行過程中的函式呼叫、區域變數及相關資訊。
    task_stack_page(current) 用來取得目前 Thread 的 Kernel Stack 所在頁面的起始位址。
    */
    info.kernel_mode_stack_address = (void *)task_stack_page(current);

    // Linux Kernel 用來描述 Process 虛擬記憶體空間的主要資料結構
    mm = current->mm;
    if (mm == NULL)
        mm = current->active_mm;

    if (mm == NULL || mm->pgd == NULL)
        return -EINVAL;

    // pgd = Page Global Directory
    info.pgd_table_address = (void *)mm->pgd;

    if (copy_to_user(user_buf, &info, sizeof(info)))
        return -EFAULT;

    return 1;
}


/*
 * Initialize all three wait queues.
 *
 * Each wait queue head must be initialized in its permanent
 * storage location. Do not copy wait_queue_head_t objects.
 */
static int __init my_wait_queue_init(void)
{
    int i;

    for (i = 0; i < MY_WAIT_QUEUE_COUNT; i++) {
        init_waitqueue_head(&my_queues[i].wq);

        atomic64_set(&my_queues[i].event_seq, 0);
        atomic_set(&my_queues[i].active, 0);
        atomic_set(&my_queues[i].broadcasts, 0);
    }

    atomic64_set(&global_wait_attempts, 0);
    atomic64_set(&global_waiter_returns, 0);
    atomic64_set(&global_wake_calls, 0);
    atomic_set(&global_active_waiters, 0);

    pr_info("my_wait_queue: initialized %d wait queues\n",
            MY_WAIT_QUEUE_COUNT);

    return 0;
}

core_initcall(my_wait_queue_init);

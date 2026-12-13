#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/syscalls.h>
#include <linux/wait.h>
#include <linux/atomic.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/pid.h>

#include "my_queue_stats.h"

#define MY_WAIT_QUEUE_COUNT 3

/*
 * Each queue has:
 *   wq          : kernel wait queue¡AWait Queue Head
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

/* Global statistics*/
static atomic64_t global_wait_attempts = ATOMIC64_INIT(0);
static atomic64_t global_waiter_returns = ATOMIC64_INIT(0);
static atomic64_t global_wake_calls = ATOMIC64_INIT(0);
static atomic_t global_active_waiters = ATOMIC_INIT(0);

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

    index = my_get_queue_index(queue_id);
    if (index < 0)
        return index;

    atomic64_inc(&global_wait_attempts);

    old_seq = atomic64_read(&my_queues[index].event_seq);

    atomic_inc(&my_queues[index].active);
    atomic_inc(&global_active_waiters);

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

    memset(&stats, 0, sizeof(stats));


    stats.version = MY_QUEUE_STATS_VERSION;
    stats.size = sizeof(stats);

    stats.tid = task_pid_vnr(current);
    stats.tgid = task_tgid_vnr(current);

    stats.wait_attempts = atomic64_read(&global_wait_attempts);

    stats.waiter_returns = atomic64_read(&global_waiter_returns);

    stats.wake_calls = atomic64_read(&global_wake_calls);

    for (i = 0; i < MY_WAIT_QUEUE_COUNT; i++) {
        active = atomic_read(&my_queues[i].active);

        if (active < 0) {
            pr_warn_once(
                "my_wait_queue: negative active count on queue %d\n",
                i + 1
            );
            active = 0;
        }

        stats.q_active[i] = (__u32)active;

        stats.q_woken_broadcast[i] = (__u32)atomic_read(&my_queues[i].broadcasts);

        stats.q_event_seq[i] = (__u64)atomic64_read(&my_queues[i].event_seq);

        total_active += active;
    }

    if (total_active < 0) total_active = 0;

    stats.active_waiters = (__u64)total_active;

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

    info.process_descriptor_address = (void *)current;

    info.kernel_mode_stack_address = (void *)task_stack_page(current);

    mm = current->mm;
    if (mm == NULL)
        mm = current->active_mm;

    if (mm == NULL || mm->pgd == NULL)
        return -EINVAL;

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

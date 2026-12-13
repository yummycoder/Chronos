#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/smp.h>
#include <linux/atomic.h>
#include <linux/cpumask.h>
#include <linux/cpu.h>
#include <linux/smp.h>
#include <linux/percpu.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/seq_file.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/shmem_fs.h>
#include <linux/pagemap.h>


MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name");
MODULE_DESCRIPTION("Timer module for multiple cores with robust round tracking");

#define MAX_CORES 1
#define TIMER_INTERVAL_NS 50000
#define SLOT_TICKS 10 // one slot = 10 ticks x 50 us = 0.5 ms of TSC: one NR slot at numerology 1,
                      // matching the one SLOT.indication the proxy issues per global-slot-checker round
#define SHM_PATH "/dev/shm/my-little-shared-memory"
#define SHARED_MEMORY_PATH "/dev/shm/my-little-shared-memory"
#define SHARED_MEMORY_SIZE 10000 // Define the size of shared memory segment
static struct hrtimer timers[MAX_CORES];
static int num_cores = 1; // Number of cores in the list
atomic64_t global_tsc = ATOMIC_INIT(0);
static int increment_value = 250; // Value to increment global_tsc by
static int dilation = 1; // Slow guest time by this factor (1 = real time), writable via sysfs
module_param(dilation, int, 0644);
MODULE_PARM_DESC(dilation, "Time dilation factor: guest time runs 1/dilation of real time");
static int slotstart = 0;
/* [chronos-sn-v2 n3iwf D038] 'S' accepted only once per round (between two 'F'); spurious ones counted */
static int s_open = 0;
static unsigned long spurious_s = 0;
module_param(spurious_s, ulong, 0444);
MODULE_PARM_DESC(spurious_s, "count of spurious second 'S' reads within one round (handled as running ticks)");
/* [chronos-sn-v2 n3iwf D003] held-state ('F') increment = inc / held_div (upstream: 1000). Integer division: with
 * inc = 119774 (2.3955 GHz / 20000), held_div 1000 -> 119 cycles/tick (rate 0.0994 %), 10000 -> 11 cycles/tick
 * (rate 0.00918 %, rounding loss 8.2 %). The effective value is logged at load and shown in /proc/global_tsc_trace. */
static int held_div = 1000;
module_param(held_div, int, 0444);
MODULE_PARM_DESC(held_div, "held-state increment divisor (upstream 1000)");
/* [chronos-sn-v2 n3iwf D003] per-tick trace ring: every global_tsc update with time, value before, amount added,
 * state byte read, case taken, round (count of 'S' starts) and CPU; tsc_before != previous after flags an external
 * writer. Read raw records from /proc/global_tsc_trace (header + ring). trace=1 at load enables it. */
static int trace = 0;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "record every global_tsc update in a ring (1<<19 records)");
struct tsc_rec { u64 t_ns; u64 tsc_before; u32 added; u32 round; char state; char kase; u8 cpu; u8 pad[5]; };
#define TRACE_N (1u << 19)
static struct tsc_rec *trace_ring;
static atomic64_t trace_head = ATOMIC64_INIT(0);
static u32 slot_round = 0;
static void trace_put(char st, char kase, u64 before, u32 added)
{
    u64 i;
    struct tsc_rec *r;
    if (!trace_ring) return;
    i = atomic64_inc_return(&trace_head) - 1;
    r = &trace_ring[i & (TRACE_N - 1)];
    r->t_ns = ktime_get_ns(); r->tsc_before = before; r->added = added; r->round = slot_round;
    r->state = st; r->kase = kase; r->cpu = (u8) smp_processor_id();
}
char buffer[100];
loff_t pos = 0;
// Export the global_tsc variable
EXPORT_SYMBOL(global_tsc);

// /proc entry
static struct proc_dir_entry *proc_entry;

static void *shm_addr;
static size_t shm_size;
static struct file *shm_file;
/* The slot-state byte, read and written by the timer: page 0 of the shared-memory file, looked up and pinned
 * once at load (process context).  The timer used kernel_read/kernel_write on the file instead -- from a hard
 * hrtimer (IRQ context) -- which sleeps when the page is locked: kcompactd migrating it under memory pressure
 * (1000 gNBs starting) made the timer schedule in IRQ ("BUG: scheduling while atomic", timer_callback on the
 * stack), stalled the CPU (RCU stall) and froze the host, its VM and with it every VM on globalsc.
 * The reference held here also keeps compaction from migrating the page. */
static struct page *shm_page;
static volatile char *shm_byte;

// Function to open the shared memory file
static int open_shared_memory(void)
{
    loff_t size;
    int err;
    shm_file = filp_open(SHM_PATH, O_RDWR | O_CREAT, 0600);
    if (IS_ERR(shm_file)) {
        printk(KERN_ALERT "Failed to open shared memory file\n");
        return PTR_ERR(shm_file);
    }

    size = i_size_read(file_inode(shm_file));
       if (size < SHARED_MEMORY_SIZE) {
        /* Write one 0-byte at (SHARED_MEMORY_SIZE - 1) to extend */
        char zero = 0;
        loff_t pos = SHARED_MEMORY_SIZE - 1;

        err = kernel_write(shm_file, &zero, 1, &pos);
        if (err < 0) {
            pr_alert("Failed to extend shared memory file: %d\n", err);
            filp_close(shm_file, NULL);
           return err;
        }
        size = SHARED_MEMORY_SIZE;
    }
    shm_size = (size_t)size;

    shm_page = shmem_read_mapping_page(file_inode(shm_file)->i_mapping, 0);
    if (IS_ERR(shm_page)) {
        err = PTR_ERR(shm_page);
        shm_page = NULL;
        pr_alert("Failed to pin the shared memory page: %d\n", err);
        filp_close(shm_file, NULL);
        return err;
    }
    shm_byte = page_address(shm_page);

    shm_addr = vmalloc(shm_size);
    if (!shm_addr) {
        filp_close(shm_file, NULL);
        printk(KERN_ALERT "Failed to allocate memory\n");
        return -ENOMEM;
    }
    return 0;
}

static void close_shared_memory(void)
{
    if (shm_addr) {
        vfree(shm_addr);
    }
    if (shm_page) {
        shm_byte = NULL;
        put_page(shm_page);
    }
    if (shm_file) {
        filp_close(shm_file, NULL);
    }
    printk(KERN_INFO "Closed shared memory file\n");
}

int read_shared_memory(void)
{
    if (!shm_addr || !shm_byte) {
        return -EINVAL;
    }
    ((char*)shm_addr)[0] = READ_ONCE(shm_byte[0]);
    return 1;
}

int write_shared_memory(const void *buf, size_t count)
{
    if (!shm_byte) {
        return -EINVAL;
    }
    WRITE_ONCE(shm_byte[0], ((const char*)buf)[0]);  /* callers write the 1-byte state ('P', 'F') */
    return 1;
}


static enum hrtimer_restart timer_callback(struct hrtimer *timer)
{
    int cpu = smp_processor_id();
    int core_index = cpu;
    int i;
    ktime_t now = ktime_get();

    if (core_index == -1) {
        pr_err("Timer callback called on unexpected CPU: %d\n", cpu);
        return HRTIMER_NORESTART;
    }

    int inc = increment_value / (dilation > 0 ? dilation : 1);
    int held = inc / (held_div > 0 ? held_div : 1000);
    u64 before = atomic64_read(&global_tsc);

            //smp_rmb(); 
   read_shared_memory();
   buffer[0]=((char*)shm_addr)[0];
               // printk(KERN_INFO "Buffer: %s\n", buffer);
   switch (buffer[0]) {
      case 'S':
       if (s_open) {
          /* [chronos-sn-v2 n3iwf D038] a second 'S' before this round's 'F': the round already started (rings showed
           * two consecutive 'S' ticks and 11 running ticks on dn/sn-gnb). Count it as the round's next running tick
           * ('P' branch), so every round advances exactly SLOT_TICKS ticks; kase 's' in the trace ring marks it. */
          write_shared_memory("P", 1);
          spurious_s++;
          if (slotstart == SLOT_TICKS - 1) { write_shared_memory("F", 1); s_open = 0; atomic64_add(held, &global_tsc); trace_put('S', 'g', before, held); }
          else { atomic64_add(inc, &global_tsc); trace_put('S', 's', before, inc); slotstart++; }
          break;
       }
       write_shared_memory("P", 1);
                s_open = 1;
                slotstart = 0;
                slot_round++;
                atomic64_add(inc, &global_tsc);
                trace_put('S', 'S', before, inc);
                break;

      case 'P':
         if (slotstart == SLOT_TICKS - 1) { // the S tick already advanced the clock once
            write_shared_memory("F", 1);
            s_open = 0;
            atomic64_add(held, &global_tsc);
            trace_put('P', 'f', before, held);
            } else {
            atomic64_add(inc, &global_tsc);
            trace_put('P', 'P', before, inc);
            slotstart++;
              }
         break;

      case 'F':
           atomic64_add(held, &global_tsc);
           trace_put('F', 'F', before, held);
           break;
      default:
          s_open = 0;
          atomic64_add(inc, &global_tsc);
          trace_put(buffer[0], 'D', before, inc);
           break;
      }

    hrtimer_forward(timer, now, ns_to_ktime(TIMER_INTERVAL_NS));
    return HRTIMER_RESTART;
}

static int global_tsc_show(struct seq_file *m, void *v)
{
    seq_printf(m, "%lld\n", atomic64_read(&global_tsc));
    return 0;
}

/* /proc/global_tsc_trace: 32-byte header {u64 head, u32 n, u32 rec_size, u32 held_div, u32 inc, u32 held, u32 pad}
 * followed by the TRACE_N records of the ring (raw, little endian) */
static ssize_t trace_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
    u32 hdr[8];
    u64 head = atomic64_read(&trace_head);
    size_t total = sizeof(hdr) + (trace_ring ? (size_t) TRACE_N * sizeof(struct tsc_rec) : 0);
    loff_t pos = *ppos;
    size_t done = 0, n;
    int inc = increment_value / (dilation > 0 ? dilation : 1);
    memcpy(hdr, &head, 8); hdr[2] = TRACE_N; hdr[3] = sizeof(struct tsc_rec); hdr[4] = held_div; hdr[5] = inc;
    hdr[6] = inc / (held_div > 0 ? held_div : 1000); hdr[7] = 0;
    if (pos >= total) return 0;
    if (pos < sizeof(hdr)) {
        n = min(count, sizeof(hdr) - (size_t) pos);
        if (copy_to_user(buf, (char *) hdr + pos, n)) return -EFAULT;
        done += n; pos += n;
    }
    if (done < count && pos < total) {
        n = min(count - done, total - (size_t) pos);
        if (copy_to_user(buf + done, (char *) trace_ring + (pos - sizeof(hdr)), n)) return -EFAULT;
        done += n; pos += n;
    }
    *ppos = pos;
    return done;
}
static const struct proc_ops trace_fops = { .proc_read = trace_read, .proc_lseek = default_llseek };  /* no NULL lseek: Python seeks */
static struct proc_dir_entry *trace_entry;

static int proc_open(struct inode *inode, struct file *file)
{
    return single_open(file, global_tsc_show, NULL);
}

static const struct proc_ops proc_fops = {
    .proc_open = proc_open,
    .proc_read = seq_read,
    .proc_lseek = seq_lseek,
    .proc_release = single_release,
};
static int __init timer_module_init(void)
{
    int i;
    struct timespec64 start_time, end_time;
    uint64_t start_tsc, end_tsc;
    const unsigned int measurement_period_us = 1000000;  // 1 second
     int ret;   

    ktime_get_real_ts64(&start_time);
    start_tsc = rdtsc();
    msleep(measurement_period_us / 1000);
    ktime_get_real_ts64(&end_time);
    end_tsc = rdtsc();

    uint64_t elapsed_ns = (end_time.tv_sec - start_time.tv_sec) * 1000000000LL +
                          (end_time.tv_nsec - start_time.tv_nsec);
    uint64_t tsc_frequency = (end_tsc - start_tsc) * 1000000000LL / elapsed_ns;

    increment_value = (tsc_frequency) / 20000;  // Increment per 100 ns
    //increment_value  = increment_value/4;
  //  increment_value += increment_value; // inflate the increment value
    printk(KERN_INFO "TSC frequency: %lld Hz, increment value: %d\n",
           tsc_frequency, increment_value);
        // Open shared memory
    ret = open_shared_memory();
    if (ret) {
        pr_err("Failed to initialize shared memory\n");
    }


    ktime_t ktime = ns_to_ktime(TIMER_INTERVAL_NS);

    if (trace) {
        trace_ring = vzalloc((size_t) TRACE_N * sizeof(struct tsc_rec));
        if (!trace_ring) pr_err("custom_tsc: no memory for the trace ring\n");
    }
    trace_entry = proc_create("global_tsc_trace", 0400, NULL, &trace_fops);
    pr_info("custom_tsc: held_div %d -> held increment %d of %d cycles/tick, trace %s\n", held_div,
            increment_value / (held_div > 0 ? held_div : 1000), increment_value, trace_ring ? "on" : "off");
    proc_entry = proc_create("global_tsc", 0, NULL, &proc_fops);
    if (!proc_entry) {
        pr_err("Error creating /proc/global_tsc entry\n");
        return -ENOMEM;
    }

    for (i = 0; i < num_cores; i++) {
        hrtimer_init(&timers[i], CLOCK_MONOTONIC, HRTIMER_MODE_ABS_HARD );
        timers[i].function = &timer_callback;
    //    set_cpus_allowed_ptr(current, cpumask_of(cpu));
        hrtimer_start(&timers[i], ktime, HRTIMER_MODE_ABS_HARD);
    }

    pr_info("Timer module initialized");
    return 0;
}

static void __exit timer_module_exit(void)
{
    int i;
    proc_remove(proc_entry);

    for (i = 0; i < num_cores; i++) {
        hrtimer_cancel(&timers[i]);
    }
    if (trace_entry) proc_remove(trace_entry);
    if (trace_ring) vfree(trace_ring);
    pr_info("Timer module unloaded. Final global_tsc value: %lld\n",
            atomic64_read(&global_tsc));
      // Close shared memory
    close_shared_memory();

}

module_init(timer_module_init);
module_exit(timer_module_exit);

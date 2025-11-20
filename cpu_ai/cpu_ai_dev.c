#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/cpumask.h>
#include <linux/smp.h>
#include <linux/kernel_stat.h>
#include <linux/kmod.h>     
#include <linux/sched.h>   
#include <linux/atomic.h>  
#include <linux/cpu_ai.h>
#include <linux/delay.h>  

#define CPU_AI_DEV_NAME "cpu_ai"

static struct cpu_ai_stats cpu_ai_mbox;
static bool snapshot_ready;  
static bool result_ready;   

static DEFINE_MUTEX(cpu_ai_lock);

/* --------- chardev 등록 --------- */

static dev_t cpu_ai_devno;
static struct cdev cpu_ai_cdev;
static struct class *cpu_ai_class;

/* --------- CPU 스냅샷 채우기 --------- */

static void cpu_ai_get_busy_total(int cpu, u64 *busy, u64 *total)
{
	struct kernel_cpustat kcp = kcpustat_cpu(cpu);
	u64 b = 0, i = 0;

	b += kcp.cpustat[CPUTIME_USER];
	b += kcp.cpustat[CPUTIME_NICE];
	b += kcp.cpustat[CPUTIME_SYSTEM];
	b += kcp.cpustat[CPUTIME_IRQ];
	b += kcp.cpustat[CPUTIME_SOFTIRQ];
	b += kcp.cpustat[CPUTIME_STEAL];
#ifdef CPUTIME_GUEST
	b += kcp.cpustat[CPUTIME_GUEST];
#endif
#ifdef CPUTIME_GUEST_NICE
	b += kcp.cpustat[CPUTIME_GUEST_NICE];
#endif

	i += kcp.cpustat[CPUTIME_IDLE];
	i += kcp.cpustat[CPUTIME_IOWAIT];

	*busy  = b;
	*total = b + i;
}

/*
 * cpu_ai_stats:
 *  - per-CPU Δ 기반 util_pct[CPU]
 *  - runqueue 상태 (nr_running, nr_iowait)
 *  - avg_util (반올림된 평균)
 *  - busy_cores (avg_util과 최소 threshold를 넘는 코어 수)
 */
static void cpu_ai_fill_snapshot(struct cpu_ai_stats *st)
{
	int cpu;
	u32 nr = 0;
	u32 sum_util = 0;
	int busiest = -1;
	u8  busiest_util = 0;
	u32 busy_cores = 0;
	u32 threshold;

	u64 busy1[CPU_AI_MAX_CPUS];
	u64 total1[CPU_AI_MAX_CPUS];
	u64 busy2[CPU_AI_MAX_CPUS];
	u64 total2[CPU_AI_MAX_CPUS];

	memset(st, 0, sizeof(*st));

	st->nr_cpus = num_online_cpus();

	/* 1) 시점 T0: 모든 온라인 CPU의 busy/total 스냅샷 */
	for_each_online_cpu(cpu) {
		if (cpu >= CPU_AI_MAX_CPUS)
			break;
		cpu_ai_get_busy_total(cpu, &busy1[cpu], &total1[cpu]);
	}

	msleep(1000);

	/* 3) 시점 T1: 다시 busy/total 읽고, Δ 기반으로 util 계산 */
	for_each_online_cpu(cpu) {
		u64 dbusy, dtotal;
		u8  u;

		if (cpu >= CPU_AI_MAX_CPUS)
			break;

		cpu_ai_get_busy_total(cpu, &busy2[cpu], &total2[cpu]);

		dbusy  = busy2[cpu]  - busy1[cpu];
		dtotal = total2[cpu] - total1[cpu];

		if (dtotal == 0)
			u = 0;
		else if (dbusy >= dtotal)
			u = 100;
		else
			u = (u8)((dbusy * 100) / dtotal);

		st->util_pct[cpu] = u;

		st->rq_nr_running[cpu] = (u16)cpu_nr_running(cpu);
		st->rq_nr_iowait[cpu]  = (u16)cpu_nr_iowait(cpu);

		sum_util += u;
		nr++;

		if (u > busiest_util) {
			busiest_util = u;
			busiest      = cpu;
		}
	}

	st->nr_cpus_reported = nr;

	if (nr == 0) {
		st->avg_util           = 0;
		st->busiest_cpu        = -1;
		st->busy_cores         = 0;
		st->ai_decision        = -1;
		st->ai_score           = 0;
		st->ai_imbalance       = 0;
		st->ai_hint_target_cpu = -1;
		return;
	}

	st->avg_util    = (sum_util + nr / 2) / nr;
	st->busiest_cpu = busiest;

	threshold = st->avg_util;
	if (threshold < 20)
		threshold = 20;

	for (cpu = 0; cpu < nr; cpu++) {
		if (st->util_pct[cpu] >= threshold)
			busy_cores++;
	}
	st->busy_cores = busy_cores;

	st->ai_decision        = -1;
	st->ai_score           = 0;
	st->ai_imbalance       = 0;
	st->ai_hint_target_cpu = -1;
}

/* --------- helper 실행 --------- */

#define HELPER_PATH "/usr/local/bin/cpu_ai_llama_helper"

static int cpu_ai_run_once_locked(void)
{
	char *argv[] = {
		(char *)HELPER_PATH,
		(char *)"cpu_ai_llama_helper",
		NULL
	};

	char *envp[] = {
		(char *)"HOME=/",
		(char *)"PATH=/sbin:/bin:/usr/sbin:/usr/bin",
		NULL
	};
	int ret;

	/* 이 시점에서:
	 *  - cpu_ai_mbox: 스냅샷이 채워져 있어야 함
	 *  - snapshot_ready = true, result_ready = false
	 */

	mutex_unlock(&cpu_ai_lock);
	ret = call_usermodehelper(HELPER_PATH, argv, envp, UMH_WAIT_PROC);
	mutex_lock(&cpu_ai_lock);

	if (ret) {
		pr_warn("cpu_ai_dev: call_usermodehelper failed: %d\n", ret);
		snapshot_ready = false;
		result_ready   = false;
		return ret;
	}

	if (!result_ready) {
		/* helper가 write() 안 했으면 에러 */
		snapshot_ready = false;
		return -EIO;
	}

	return 0;
}

int cpu_ai_run_llama(struct cpu_ai_stats *out)
{
	int ret;

	if (!out)
		return -EINVAL;

	mutex_lock(&cpu_ai_lock);

	snapshot_ready = false;
	result_ready   = false;

	cpu_ai_fill_snapshot(&cpu_ai_mbox);
	snapshot_ready = true;
	result_ready   = false;

	ret = cpu_ai_run_once_locked();
	if (ret) {
		mutex_unlock(&cpu_ai_lock);
		return ret;
	}

	*out = cpu_ai_mbox;

	snapshot_ready = false;
	result_ready   = false;

	mutex_unlock(&cpu_ai_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(cpu_ai_run_llama);


static ssize_t cpu_ai_read(struct file *filp, char __user *ubuf, size_t len, loff_t *ppos)
{
	struct cpu_ai_stats tmp;
	int ret;

	if (len < sizeof(struct cpu_ai_stats))
		return -EINVAL;

	mutex_lock(&cpu_ai_lock);

	/* 1) 이미 결과가 준비되어 있는 경우:
	 *    - 보통: 시스템콜이 두 번째로 읽거나, 다른 리더가 결과만 필요할 때
	 */
	if (result_ready) {
		tmp = cpu_ai_mbox;
		result_ready   = false;
		snapshot_ready = false;
		mutex_unlock(&cpu_ai_lock);

		if (copy_to_user(ubuf, &tmp, sizeof(tmp)))
			return -EFAULT;

		return sizeof(tmp);
	}

	/* 2) 스냅샷은 준비됐고 결과는 아직: helper의 read()라고 가정하고 스냅샷만 넘겨줌 */
	if (snapshot_ready && !result_ready) {
		tmp = cpu_ai_mbox;
		mutex_unlock(&cpu_ai_lock);

		if (copy_to_user(ubuf, &tmp, sizeof(tmp)))
			return -EFAULT;

		return sizeof(tmp);
	}

	/* 3) 둘 다 false → "완전 idle" 상태.
	 *    → 이 read()는 시스템콜에서 오는 첫 번째 read 라고 보고,
	 *      여기서 스냅샷 채우고 helper를 동기적으로 돌린 다음,
	 *      최종 결과를 유저에게 바로 넘김. 
	 */
	if (!snapshot_ready && !result_ready) {
		struct cpu_ai_stats snap;
		char *argv[] = {
			(char *)HELPER_PATH,
			(char *)"cpu_ai_llama_helper",
			NULL,
		};
		char *envp[] = {
			(char *)"HOME=/",
			(char *)"PATH=/usr/local/bin:/sbin:/bin:/usr/sbin:/usr/bin",
			NULL,
		};

		/* 스냅샷 채우고 mailbox에 저장 */
		cpu_ai_fill_snapshot(&snap);
		cpu_ai_mbox     = snap;
		snapshot_ready  = true;
		result_ready    = false;
		mutex_unlock(&cpu_ai_lock);

		/* helper 실행, read, write 끝날 때까지 블록 */
		ret = call_usermodehelper(HELPER_PATH, argv, envp, UMH_WAIT_PROC);
		if (ret) {
			pr_warn("cpu_ai_dev: helper failed: %d\n", ret);
			mutex_lock(&cpu_ai_lock);
			snapshot_ready = false;
			result_ready   = false;
			mutex_unlock(&cpu_ai_lock);
			return ret;
		}

		/* helper가 write()로 결과를 넣었는지 확인 */
		mutex_lock(&cpu_ai_lock);
		if (!result_ready) {
			/* helper가 write를 안 했으면 */
			snapshot_ready = false;
			mutex_unlock(&cpu_ai_lock);
			return -EIO;
		}

		tmp = cpu_ai_mbox;
		/* 한 번 넘겨줬으니 초기화 */
		result_ready   = false;
		snapshot_ready = false;
		mutex_unlock(&cpu_ai_lock);

		if (copy_to_user(ubuf, &tmp, sizeof(tmp)))
			return -EFAULT;

		return sizeof(tmp);
	}

	mutex_unlock(&cpu_ai_lock);
	return -EAGAIN;
}

static ssize_t cpu_ai_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct cpu_ai_stats tmp;

	/* helper가 결과를 쓸 때만 호출되는 걸 기대하므로, 스냅샷이 준비되어 있고 아직 결과가 없는 상태에서만 허용 */
	mutex_lock(&cpu_ai_lock);
	if (!snapshot_ready || result_ready) {
		mutex_unlock(&cpu_ai_lock);
		return -EINVAL;
	}
	mutex_unlock(&cpu_ai_lock);

	if (len < sizeof(tmp))
		return -EINVAL;

	if (copy_from_user(&tmp, ubuf, sizeof(tmp)))
		return -EFAULT;

	mutex_lock(&cpu_ai_lock);
	cpu_ai_mbox  = tmp;
	result_ready = true;
	/* snapshot_ready 는 read() 쪽에서 정리 */
	mutex_unlock(&cpu_ai_lock);

	return sizeof(tmp);
}

static int cpu_ai_open(struct inode *ino, struct file *filp)
{
	return 0;
}

static int cpu_ai_release(struct inode *ino, struct file *filp)
{
	return 0;
}

static const struct file_operations cpu_ai_fops = {
	.owner   = THIS_MODULE,
	.open    = cpu_ai_open,
	.release = cpu_ai_release,
	.read    = cpu_ai_read,
	.write   = cpu_ai_write,
};

/* --------- 모듈 init/exit --------- */

static int __init cpu_ai_init(void)
{
	int err;
	struct device *dev;

	mutex_init(&cpu_ai_lock);
	snapshot_ready    = false;
	result_ready      = false;
	cpu_ai_prev_valid = false;

	err = alloc_chrdev_region(&cpu_ai_devno, 0, 1, CPU_AI_DEV_NAME);
	if (err)
		return err;

	cdev_init(&cpu_ai_cdev, &cpu_ai_fops);
	err = cdev_add(&cpu_ai_cdev, cpu_ai_devno, 1);
	if (err)
		goto err_cdev;

	cpu_ai_class = class_create(CPU_AI_DEV_NAME);
	if (IS_ERR(cpu_ai_class)) {
		err = PTR_ERR(cpu_ai_class);
		goto err_class;
	}

	dev = device_create(cpu_ai_class, NULL, cpu_ai_devno, NULL, CPU_AI_DEV_NAME);
	if (IS_ERR(dev)) {
		err = PTR_ERR(dev);
		goto err_dev;
	}

	pr_info("cpu_ai_dev: registered /dev/%s (major=%d minor=%d)\n",
		CPU_AI_DEV_NAME, MAJOR(cpu_ai_devno), MINOR(cpu_ai_devno));
	return 0;

err_dev:
	class_destroy(cpu_ai_class);
err_class:
	cdev_del(&cpu_ai_cdev);
err_cdev:
	unregister_chrdev_region(cpu_ai_devno, 1);
	return err;
}

static void __exit cpu_ai_exit(void)
{
	device_destroy(cpu_ai_class, cpu_ai_devno);
	class_destroy(cpu_ai_class);
	cdev_del(&cpu_ai_cdev);
	unregister_chrdev_region(cpu_ai_devno, 1);

	pr_info("cpu_ai_dev: unloaded\n");
}

module_init(cpu_ai_init);
module_exit(cpu_ai_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CPU AI device with usermode LLaMA helper (/dev/cpu_ai)");
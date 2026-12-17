#include "threadpool.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REPEAT 5

static double now_ms(void) {
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* 忙等 ms 毫秒。不用 nanosleep：睡眠会让出 CPU，测出来的就不是并行加速比 */
static void busy_wait_ms(double ms) {
	double end = now_ms() + ms;

	while (now_ms() < end) {
		/* 空转 */
	}
}

static void task_nop(void *arg) {
	(void)arg;
}

static void task_busy_100us(void *arg) {
	(void)arg;
	busy_wait_ms(0.1);
}

/* ---------------------------------------------------------------- */

/* 向 nthreads 个线程的池提交 ntasks 个空任务，返回每任务纳秒数 */
static double bench_empty(int nthreads, int ntasks) {
	double      best = 1e18;

	for (int r = 0; r < REPEAT; r++) {
		threadpool *p   = NULL;
		double      t0;
		double      t1;

		if (threadpool_create(nthreads, &p) != TPOOL_OK) {
			return -1.0;
		}
		t0 = now_ms();
		for (int i = 0; i < ntasks; i++) {
			(void)threadpool_submit(p, task_nop, NULL);
		}
		(void)threadpool_wait(p);
		t1 = now_ms();

		threadpool_destroy(p);

		if (t1 - t0 < best) {
			best = t1 - t0;
		}
	}
	return best * 1e6 / (double)ntasks;   /* ms -> ns，再摊到每个任务 */
}

/* 每任务新建一个线程并 join，返回每任务纳秒数 */
static void *trivial_thread(void *arg) {
	(void)arg;
	return NULL;
}

static double bench_thread_per_task(int ntasks) {
	double best = 1e18;

	for (int r = 0; r < REPEAT; r++) {
		double t0 = now_ms();

		for (int i = 0; i < ntasks; i++) {
			pthread_t tid;

			if (pthread_create(&tid, NULL, trivial_thread, NULL) != 0) {
				return -1.0;
			}
			(void)pthread_join(tid, NULL);
		}
		double t1 = now_ms();

		if (t1 - t0 < best) {
			best = t1 - t0;
		}
	}
	return best * 1e6 / (double)ntasks;
}

/* 固定工作量任务的总耗时（毫秒） */
static double bench_busy(int nthreads, int ntasks) {
	double best = 1e18;

	for (int r = 0; r < REPEAT; r++) {
		threadpool *p = NULL;
		double      t0;

		if (threadpool_create(nthreads, &p) != TPOOL_OK) {
			return -1.0;
		}
		t0 = now_ms();
		for (int i = 0; i < ntasks; i++) {
			(void)threadpool_submit(p, task_busy_100us, NULL);
		}
		(void)threadpool_wait(p);
		double t1 = now_ms();

		threadpool_destroy(p);

		if (t1 - t0 < best) {
			best = t1 - t0;
		}
	}
	return best;
}

/* ---------------------------------------------------------------- */
/* [4] 积压时的内存峰值                                              */
/* ---------------------------------------------------------------- */

static void task_busy_3us(void *arg) {
	(void)arg;
	busy_wait_ms(0.003);
}

/* 当前进程的 RSS 峰值（Linux 上 ru_maxrss 的单位是 KiB）。 */
static long rss_peak_kib(void) {
	struct rusage ru;

	if (getrusage(RUSAGE_SELF, &ru) != 0) {
		return -1;
	}
	return (long)ru.ru_maxrss;
}

/*
 * 在子进程里跑一遍积压，打印结果后直接 _exit。
 *
 * 为什么要 fork：ru_maxrss 是"本进程曾经达到的最高水位"，只会涨不会跌。
 * 同一个进程里先跑无界再跑有界，第二个数字必然包含第一个的峰值，无法比较。
 * 两个独立进程各测各的，才是可以并排看的两个数。
 *
 * 为什么不 destroy 之后再退出：destroy 会排空队列，有界那一组要花
 * 提交数 × 任务耗时（秒级），而这一组关心的只是"积压期间"的内存。
 * 子进程直接 _exit 把整个地址空间交还给内核，不需要走优雅停机。
 */
static void bench_backlog_child(int mode, size_t cap, int ntasks) {
	static const char *labels[] = { "无界", "有界(64)", "有界(64,截止)" };
	threadpool     *p    = NULL;
	size_t          peak = 0;
	double          t0;
	int             submitted = 0;
	tpool_status    st;

	st = (mode == 0) ? threadpool_create(1, &p)
	                 : threadpool_create_bounded(1, cap, &p);
	if (st != TPOOL_OK) {
		printf("  创建失败：%s\n", threadpool_status_string(st));
		(void)fflush(stdout);
		_exit(1);
	}

	t0 = now_ms();
	for (int i = 0; i < ntasks; i++) {
		if (mode == 0) {
			st = threadpool_submit(p, task_busy_3us, NULL);
		} else if (mode == 1) {
			st = threadpool_submit_wait(p, task_busy_3us, NULL);
		} else {
			/*
			 * 每次重算截止时间：这是调用方的真实做法（每次提交都从"现在"起算），
			 * 因此这一行包含一次 clock_gettime。把截止时间只算一次会低估使用成本。
			 */
			struct timespec deadline;

			(void)threadpool_deadline_after(&deadline, 300000);
			st = threadpool_submit_wait_until(p, task_busy_3us, NULL, &deadline);
		}
		if (st != TPOOL_OK) {
			break;   /* 三种模式下都不该发生（截止时间在 300 s 之后），发生就如实报告 */
		}
		submitted++;

		/* 每 1024 次采一次队列深度：逐次采样会让提交端变慢，
		 * 反而让消费端追上来，测出来的积压偏小。 */
		if ((i & 1023) == 0) {
			size_t q = threadpool_queued(p);

			if (q > peak) {
				peak = q;
			}
		}
	}
	{
		size_t q = threadpool_queued(p);

		if (q > peak) {
			peak = q;
		}
	}

	printf("  %-14s %8d %10.1f %10zu %8llu %8llu %10ld\n",
	       labels[mode],
	       submitted,
	       now_ms() - t0,
	       peak,
	       threadpool_backpressure(p),
	       threadpool_timeouts(p),
	       rss_peak_kib());

	(void)fflush(stdout);
	_exit(0);
}

static void bench_backlog(int ntasks) {
	printf("\n[4][5] 积压：1 个工作线程，每任务忙等 3 µs，提交 %d 个任务\n", ntasks);
	printf("  %-14s %8s %10s %10s %8s %8s %10s\n",
	       "队列", "提交数", "耗时(ms)", "峰值深度", "背压", "超时", "RSS峰值(KiB)");

	/*
	 *
	 * stdout 接到管道或文件时是全缓冲的，已经打印的内容还留在父进程的用户态
	 * 缓冲区里。fork 之后子进程继承的是这份缓冲区的副本，子进程里任何一次
	 * 那一行"一起写出去——于是表头与前三组结果被重复打印 N 次，而每一行看起来
	 * 都是合法的，不报任何错。这类重复输出只有在管道下才出现：接终端时是行缓冲，
	 * printf 早就写出去了。
	 */
	(void)fflush(stdout);

	for (int mode = 0; mode < 3; mode++) {
		pid_t pid = fork();

		if (pid == 0) {
			bench_backlog_child(mode, 64, ntasks);
			_exit(0);   /* 不会走到这里 */
		}
		if (pid < 0) {
			printf("  fork 失败\n");
			return;
		}
		(void)waitpid(pid, NULL, 0);
		(void)fflush(stdout);
	}
}

/* ---------------------------------------------------------------- */

int main(void) {
	const int sizes[] = { 1, 2, 4, 8 };
	const int nsizes  = (int)(sizeof sizes / sizeof sizes[0]);

	printf("线程池基准（单位：每任务纳秒，%d 轮取最小值）\n", REPEAT);
	printf("========================================================================\n");

	printf("\n[1] 空任务：提交 → 调度 → 执行 → 回收\n");
	printf("  %-8s %12s %12s %14s\n", "线程数", "任务数", "ns/任务", "任务/秒");
	for (int i = 0; i < nsizes; i++) {
		int    ntasks = 200000;
		double ns;

		if (sizes[i] > 8) {
			continue;
		}
		ns = bench_empty(sizes[i], ntasks);
		if (ns < 0) {
			printf("  %-8d 创建失败\n", sizes[i]);
			continue;
		}
		printf("  %-8d %12d %12.1f %14.0f\n",
		       sizes[i], ntasks, ns, 1e9 / ns);
	}

	printf("\n[2] 对照：每个任务新建一个线程再 join\n");
	{
		int    ntasks = 20000;
		double ns     = bench_thread_per_task(ntasks);

		if (ns > 0) {
			printf("  %-8s %12d %12.1f %14.0f\n", "—", ntasks, ns, 1e9 / ns);
		}
	}

	printf("\n[3] 固定工作量：每任务忙等 100 µs，共 1000 个任务\n");
	{
		int    ntasks = 1000;
		double base   = bench_busy(1, ntasks);

		printf("  %-8s %12s %12s %14s\n", "线程数", "总耗时(ms)", "加速比", "效率");
		for (int i = 0; i < nsizes; i++) {
			double t = bench_busy(sizes[i], ntasks);

			if (t <= 0) {
				continue;
			}
			printf("  %-8d %12.1f %12.2f %13.0f%%\n",
			       sizes[i], t, base / t, 100.0 * (base / t) / (double)sizes[i]);
		}
	}

	bench_backlog(200000);

	printf("\n说明：加速比以 1 线程为基准；效率 = 加速比 / 线程数。\n");
	printf("      [4][5] 的三行来自三个独立的子进程（ru_maxrss 是进程级高水位，\n");
	printf("      同一进程内先跑一组再跑另一组，后面的数会包含前面的峰值）。\n");
	return 0;
}

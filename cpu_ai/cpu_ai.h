/* include/linux/cpu_ai.h */
#ifndef _CPU_AI_H
#define _CPU_AI_H

#include <linux/types.h>

#define CPU_AI_MAX_CPUS 64
#define CPU_AI_COMMENT_LEN 128

struct cpu_ai_stats {
	__u32 nr_cpus;          /* CPU 개수 */
	__u32 nr_cpus_reported; /* 실제로 채운 코어 수 (<= MAX_CPUS) */

	__u16 rq_nr_running[CPU_AI_MAX_CPUS]; /* 각 CPU의 runnable task 수 */
	__u16 rq_nr_iowait[CPU_AI_MAX_CPUS];  /* 각 CPU의 iowait task 수 */

	/* per-CPU 최근 사용률 (0~100%) */
	__u8  util_pct[CPU_AI_MAX_CPUS];

	__u32 avg_util;        /* 전체 평균 util (0~100) */
	__s32 busiest_cpu;     /* 가장 바쁜 코어 번호, 없으면 -1 */
	__u32 busy_cores;      /* avg_util 이상인 코어 수 */


	__s32 ai_decision;      /* -1=unknown, 0=low, 1=normal, 2=hot */
	__u32 ai_score;         /* 0~100 점수 */

	__u32 ai_imbalance;     /* 코어 간 부하 불균형 (0~100, helper 계산) */
	__s32 ai_hint_target_cpu; /* heavy task 넣기 좋은 코어, 없으면 -1 */

	char  ai_comment[CPU_AI_COMMENT_LEN];
};
int cpu_ai_run_llama(struct cpu_ai_stats *st);

#endif
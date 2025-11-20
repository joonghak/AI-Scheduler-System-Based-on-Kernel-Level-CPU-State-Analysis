// test_cpu_ai.c
#define _GNU_SOURCE
#include <unistd.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define CPU_AI_MAX_CPUS 64
#define CPU_AI_COMMENT_LEN 128

struct cpu_ai_stats {
	uint32_t nr_cpus;
	uint32_t nr_cpus_reported;

	uint16_t rq_nr_running[CPU_AI_MAX_CPUS];
	uint16_t rq_nr_iowait[CPU_AI_MAX_CPUS];

	uint8_t  util_pct[CPU_AI_MAX_CPUS];

	uint32_t avg_util;
	int32_t  busiest_cpu;
	uint32_t busy_cores;

	int32_t  ai_decision;
	uint32_t ai_score;

	uint32_t ai_imbalance;
	int32_t  ai_hint_target_cpu;
	char     ai_comment[CPU_AI_COMMENT_LEN];
};

#ifndef __NR_cpu_ai_query
#define __NR_cpu_ai_query 548
#endif

static long cpu_ai_query(struct cpu_ai_stats *st)
{
	return syscall(__NR_cpu_ai_query, st);
}

static const char *decision_str(int d)
{
	switch (d) {
	case -1: return "UNKNOWN";
	case  0: return "LOW / idle-ish";
	case  1: return "NORMAL / stable";
	case  2: return "HOT / overloaded";
	default: return "??";
	}
}

static void print_bar(const char *label, double ratio)
{
	int width = 30;
	int filled = (int)(ratio * width);
	int i;

	if (filled > width) filled = width;
	if (filled < 0) filled = 0;

	printf("%-14s [", label);
	for (i = 0; i < width; i++) {
		if (i < filled) putchar('#');
		else putchar('.');
	}
	printf("]\n");
}

int main(void)
{
	struct cpu_ai_stats st;
	long ret;
	int i;

	memset(&st, 0, sizeof(st));

	ret = cpu_ai_query(&st);
	if (ret < 0) {
		perror("cpu_ai_query");
		return 1;
	}

	printf("=== CPU STATS ===\n");
	printf("  nr_cpus          : %u\n", st.nr_cpus);
	printf("  reported cpus    : %u\n", st.nr_cpus_reported);
	printf("  avg util         : %u %%\n", st.avg_util);
	printf("  busiest cpu      : %d\n", st.busiest_cpu);
	printf("  busy cores       : %u\n", st.busy_cores);

	printf("\nper-CPU util (%%):\n");
	for (i = 0; i < (int)st.nr_cpus_reported; i++) {
		printf("  cpu%-2d : %3u\n", i, st.util_pct[i]);
	}

	printf("\n--- AI inference ---\n");
	printf("  decision         : %d (%s)\n",
	       st.ai_decision, decision_str(st.ai_decision));
	printf("  score            : %u / 100\n", st.ai_score);
	printf("  imbalance        : %u / 100\n", st.ai_imbalance);
	printf("  hint target cpu  : %d\n", st.ai_hint_target_cpu);
	printf("  comment         : %s\n", st.ai_comment);

	printf("\n--- Bars ---\n");
	if (st.nr_cpus_reported > 0) {
		double busy_ratio = (double)st.busy_cores /
		                    (double)st.nr_cpus_reported;
		print_bar("busy cores", busy_ratio);
	}
	print_bar("avg util", st.avg_util / 100.0);
	print_bar("score", st.ai_score / 100.0);
	print_bar("imbalance", st.ai_imbalance / 100.0);

	

	return 0;
}
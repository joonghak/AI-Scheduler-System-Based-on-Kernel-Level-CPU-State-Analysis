#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/cpu_ai.h>

SYSCALL_DEFINE1(cpu_ai_query, struct cpu_ai_stats __user *, u_st)
{
	struct cpu_ai_stats st;
	int ret;

	if (!u_st)
		return -EINVAL;

	/* 드라이버의 헬퍼 함수 호출 */
	ret = cpu_ai_run_llama(&st);
	if (ret)
		return ret;

	/* 유저 공간으로 결과 복사 */
	if (copy_to_user(u_st, &st, sizeof(st)))
		return -EFAULT;

	return 0;
}
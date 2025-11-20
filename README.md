# AI-Augmented Operating Systems: External Inference for Kernel-Level CPU Load Analysis

## 1. 시스템 개요

이 프로젝트는 커널이 수집한 실시간 CPU 상태를 사용자 공간의 LLM에게 전달하여, AI가 분석한 스케줄링 힌트를 다시 커널이 받아 활용하는 Brain-Offloading 구조를 구현한다.

커널은 call_usermodehelper() 를 UMH_WAIT_PROC 모드로 실행하며, 헬퍼 프로세스가 종료될 때까지 완전히 blocking 상태로 대기한다.

## 2. Interaction Flow (동작 흐름)

![Call Flow](call_flow.png)

## 3. 커뮤니케이션 프로토콜 (cpu_ai_stats)

### Kernel → AI
- util_pct[] : CPU별 사용률
- rq_nr_running[] : 런큐 대기 수

### AI → Kernel
- ai_decision (s32): 0=여유, 1=보통, 2=과부하
- ai_hint_target_cpu : 추천 대상 CPU
- ai_comment (char[]): 분석 코멘트


## 4. 배포 절차 (Deployment Guide)

### 4.1 커널 설정

(1) 시스템 콜 등록 (syscall_64.tbl)

    548    common    cpu_ai_query    sys_cpu_ai_query

(2) 드라이버 Makefile 추가

    obj-y += cpu_ai_dev.o

(3) 스케줄러 심볼 export (kernel/sched/core.c)

    unsigned int cpu_nr_running(int cpu) { return cpu_rq(cpu)->nr_running; }
    EXPORT_SYMBOL_GPL(cpu_nr_running);

    unsigned int cpu_nr_iowait(int cpu) {
    #ifdef CONFIG_SMP
        return atomic_read(&cpu_rq(cpu)->nr_iowait);
    #else
        return 0;
    #endif
    }
    EXPORT_SYMBOL_GPL(cpu_nr_iowait);

(4) 커널 빌드

    cp /boot/config-$(uname -r) .config
    make olddefconfig
    make -j"$(nproc)"
    sudo make modules_install && sudo make install
    sudo reboot

---

## 4.2 사용자 공간 설정

(1) Ollama + LLaMA 설치

    curl -fsSL https://ollama.com/install.sh | sh
    ollama pull llama3

(2) 헬퍼 설치

    gcc -O2 cpu_ai_llama_helper.c -o cpu_ai_llama_helper
    sudo cp cpu_ai_llama_helper /usr/local/bin/
    sudo chmod 755 /usr/local/bin/cpu_ai_llama_helper

---

## 5. 실행 테스트

    gcc -o test_cpu_ai test_cpu_ai.c
    sudo ./test_cpu_ai

예상 출력 예:

    === CPU AI STATS ===
      nr_cpus          : 8
      avg util         : 45 %
      busiest cpu      : 2
    --- AI inference ---
      decision         : 2 (Hot)
      score            : 85
      imbalance        : 70
      target cpu hint  : 5
      comment          : "Core 2 is overloaded. Recommend migrating tasks to Core 5."

---

## 6. 향후 계획 (Future Roadmap)

- AI가 제안한 CPU 힌트를 커널이 직접 스케줄러에 반영
- 과부하 시 자동 affinity 조정
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdarg.h>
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

static FILE *logf = NULL;

static void log_msg(const char *fmt, ...)
{
    if (!logf) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    fprintf(logf, "\n");
    fflush(logf);
    va_end(ap);
}

#define LLAMA_CMD "/usr/local/bin/ollama run llama3"

/* ---------- /dev/cpu_ai에서 struct 읽기 ---------- */

static int read_cpu_ai_stats(int fd, struct cpu_ai_stats *st)
{
    ssize_t n;
    size_t off = 0;
    unsigned char *p = (unsigned char *)st;

    memset(st, 0, sizeof(*st));

    while (off < sizeof(*st)) {
        n = read(fd, p + off, sizeof(*st) - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("read(/dev/cpu_ai)");
            return -1;
        }
        if (n == 0) {
            fprintf(stderr, "read(/dev/cpu_ai): EOF (short read)\n");
            return -1;
        }
        off += (size_t)n;
    }

    return 0;
}

/* ---------- 입력 struct → JSON ---------- */

static void build_input_json(const struct cpu_ai_stats *st, char *buf, size_t buf_sz)
{
    int i;
    size_t off = 0;
    int r;

    r = snprintf(buf + off, buf_sz - off,
                 "{"
                 "\"nr_cpus\":%u,"
                 "\"nr_cpus_reported\":%u,"
                 "\"rq_nr_running\":[",
                 st->nr_cpus, st->nr_cpus_reported);
    if (r < 0) goto done;
    off += (size_t)r;

    for (i = 0; i < (int)st->nr_cpus_reported && i < CPU_AI_MAX_CPUS; i++) {
        r = snprintf(buf + off, buf_sz - off,
                     "%s%u",
                     (i == 0 ? "" : ","),
                     (unsigned)st->rq_nr_running[i]);
        if (r < 0) goto done;
        off += (size_t)r;
    }

    r = snprintf(buf + off, buf_sz - off, "],\"rq_nr_iowait\":[");
    if (r < 0) goto done;
    off += (size_t)r;

    for (i = 0; i < (int)st->nr_cpus_reported && i < CPU_AI_MAX_CPUS; i++) {
        r = snprintf(buf + off, buf_sz - off,
                     "%s%u",
                     (i == 0 ? "" : ","),
                     (unsigned)st->rq_nr_iowait[i]);
        if (r < 0) goto done;
        off += (size_t)r;
    }

    r = snprintf(buf + off, buf_sz - off, "],\"util_pct\":[");
    if (r < 0) goto done;
    off += (size_t)r;

    for (i = 0; i < (int)st->nr_cpus_reported && i < CPU_AI_MAX_CPUS; i++) {
        r = snprintf(buf + off, buf_sz - off,
                     "%s%u",
                     (i == 0 ? "" : ","),
                     (unsigned)st->util_pct[i]);
        if (r < 0) goto done;
        off += (size_t)r;
    }

    r = snprintf(buf + off, buf_sz - off,
                 "],"
                 "\"avg_util\":%u,"
                 "\"busiest_cpu\":%d,"
                 "\"busy_cores\":%u"
                 "}",
                 st->avg_util,
                 st->busiest_cpu,
                 st->busy_cores);
    if (r < 0) goto done;
    off += (size_t)r;

done:
    if (off >= buf_sz)
        buf[buf_sz - 1] = '\0';
    else
        buf[off] = '\0';
}

static void build_prompt(const char *input_json, char *prompt, size_t prompt_sz)
{
    snprintf(prompt, prompt_sz,
        "You are a CPU load analyzer for an OS scheduler.\n"
        "\n"
        "You receive the current CPU state as a JSON object with these fields:\n"
        "- nr_cpus: integer, number of online CPUs in the system.\n"
        "- nr_cpus_reported: integer, number of CPUs actually present in arrays (0..nr_cpus_reported-1).\n"
        "- rq_nr_running: array[int], length = nr_cpus_reported.\n"
        "    rq_nr_running[i] is the number of runnable tasks on CPU i (runqueue length).\n"
        "- rq_nr_iowait: array[int], length = nr_cpus_reported.\n"
        "    rq_nr_iowait[i] is the number of tasks on CPU i waiting for IO.\n"
        "- util_pct: array[int 0..100], length = nr_cpus_reported.\n"
        "    util_pct[i] is an approximate recent CPU utilization percentage for CPU i.\n"
        "- avg_util: int 0..100.\n"
        "    Average of util_pct over all reported CPUs.\n"
        "- busiest_cpu: int (0..nr_cpus_reported-1 or -1).\n"
        "    Index of the CPU with the highest util_pct, or -1 if none.\n"
        "- busy_cores: int.\n"
        "    Number of CPUs whose util_pct is greater than or equal to avg_util.\n"
        "\n"
        "You must output a JSON object with exactly these fields:\n"
        "{\n"
        "  \"ai_decision\": <int, -1 or 0 or 1 or 2>,\n"
        "  \"ai_score\": <int, 0..100>,\n"
        "  \"ai_imbalance\": <int, 0..100>,\n"
        "  \"ai_hint_target_cpu\": <int, -1 or 0..(nr_cpus_reported-1)>,\n"
        "  \"ai_comment\": <short ascii string>\n"
        "}\n"
        "\n"
        "Semantics:\n"
        "- ai_decision:\n"
        "    -1: unknown / not enough information.\n"
        "     0: system is mostly idle or very lightly loaded.\n"
        "     1: normal load, no serious issues.\n"
        "     2: hot / overloaded, high utilization or strong imbalance.\n"
        "- ai_score: overall load/severity score (0 = completely idle, 100 = extremely hot).\n"
        "- ai_imbalance: how imbalanced the load is across CPUs\n"
        "    (0 = perfectly balanced, larger values = some CPUs are much busier than others).\n"
        "- ai_hint_target_cpu: index of a good CPU to place a new heavy task.\n"
        "    Use -1 if the load is low or if there is no clear preference.\n"
        "- ai_comment: a concise human-readable explanation in English (ASCII only).\n"
        "    It should be one or two short sentences, up to around 100 ASCII characters.\n"
        "    It should briefly explain why the decision and score were chosen."
        "\n"
        "Guidelines:\n"
        "- Consider util_pct[i] as the primary signal of per-CPU load.\n"
        "- If avg_util < 20 and all util_pct[i] < 40, treat the system as low load:\n"
        "    ai_decision=0, ai_score around 0..30, ai_imbalance small.\n"
        "- If avg_util is between 20 and 70 and there is no extreme imbalance,\n"
        "    treat as normal load: ai_decision=1, ai_score around 30..70.\n"
        "- If any util_pct[i] >= 90 or avg_util >= 70, treat as hot:\n"
        "    ai_decision=2, ai_score around 70..100.\n"
        "- Estimate imbalance using the spread between busiest and least loaded CPUs:\n"
        "    let max_u = max(util_pct), min_u = min(util_pct).\n"
        "    ai_imbalance should roughly grow with (max_u - min_u).\n"
        "- For ai_hint_target_cpu when placing a new heavy task:\n"
        "    * Prefer a CPU with lower util_pct and smaller rq_nr_running.\n"
        "    * If the system is overall idle, you may return -1 to indicate no strong preference.\n"
        "    * If the system is hot but some CPUs are much cooler than others,\n"
        "      point to one of the coolest CPUs.\n"
        "\n"
        "Rules:\n"
        "- Output MUST be a single JSON object.\n"
        "- Do NOT include any explanations, comments, Markdown, or backticks.\n"
        "- Do NOT include any extra fields.\n"
        "- Do NOT wrap the JSON in code fences.\n"
        "- Use only ASCII characters.\n"
        "\n"
        "Now here is the input JSON:\n"
        "%s\n",
        input_json);
}


static int run_llama(const char *prompt, char *out, size_t out_sz)
{
    char tmp_template[] = "/tmp/cpu_ai_promptXXXXXX";
    int tmp_fd;
    FILE *fp;
    char cmd[512];
    size_t nread = 0;

    tmp_fd = mkstemp(tmp_template);
    if (tmp_fd < 0) {
        perror("mkstemp");
        return -1;
    }

    ssize_t n = write(tmp_fd, prompt, strlen(prompt));
    if (n < 0) {
        perror("write(tmp_prompt)");
        close(tmp_fd);
        unlink(tmp_template);
        return -1;
    }

    close(tmp_fd);

    int r = snprintf(cmd, sizeof(cmd), "%s < %s", LLAMA_CMD, tmp_template);
    if (r < 0 || (size_t)r >= sizeof(cmd)) {
        fprintf(stderr, "LLAMA_CMD too long\n");
        unlink(tmp_template);
        return -1;
    }

    fp = popen(cmd, "r");
    if (!fp) {
        perror("popen");
        unlink(tmp_template);
        return -1;
    }

    while (!feof(fp) && nread + 1 < out_sz) {
        size_t x = fread(out + nread, 1, out_sz - 1 - nread, fp);
        if (x == 0)
            break;
        nread += x;
    }
    out[nread] = '\0';

    int status = pclose(fp);
    if (status != 0) {
        fprintf(stderr, "[cpu_ai_helper] LLaMA exit status=%d\n", status);
        unlink(tmp_template);
    return -1;
    }
    unlink(tmp_template);
    return 0;
}

/* ---------- stdout에서 JSON 객체 추출 ---------- */

static int extract_json_object(const char *src, char *dst, size_t dst_sz)
{
    const char *p = strchr(src, '{');
    int depth = 0;
    size_t i = 0;

    if (!p)
        return -1;

    for (; *p; p++) {
        char c = *p;
        if (c == '{') {
            if (depth == 0) {
                if (i + 1 >= dst_sz)
                    return -1;
                dst[i++] = c;
            } else {
                if (i + 1 < dst_sz)
                    dst[i++] = c;
            }
            depth++;
        } else if (c == '}') {
            if (depth > 0 && i + 1 < dst_sz)
                dst[i++] = c;
            depth--;
            if (depth == 0) {
                dst[i] = '\0';
                return 0;
            }
        } else {
            if (depth > 0 && i + 1 < dst_sz)
                dst[i++] = c;
        }

        if (depth < 0)
            break;
    }

    return -1;
}

/* ---------- JSON에서 ai_* 값 파싱 ---------- */

static int parse_json_result(const char *json, struct cpu_ai_stats *st)
{
    const char *p;
    char *end;
    long v;

    p = strstr(json, "\"ai_decision\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    v = strtol(p, &end, 10);
    st->ai_decision = (int32_t)v;

    p = strstr(json, "\"ai_score\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    v = strtol(p, &end, 10);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    st->ai_score = (uint32_t)v;

    p = strstr(json, "\"ai_imbalance\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    v = strtol(p, &end, 10);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    st->ai_imbalance = (uint32_t)v;

    p = strstr(json, "\"ai_hint_target_cpu\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    v = strtol(p, &end, 10);
    st->ai_hint_target_cpu = (int32_t)v;


    p = strstr(json, "\"ai_comment\"");
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '\"') return -1;
    p++;
    
    char *dst = st->ai_comment;
    size_t k = 0;
    
    while (*p && *p != '\"' && k + 1 < CPU_AI_COMMENT_LEN) {
        dst[k++] = *p++;
    }
    dst[k] = '\0';
    if (dst[0] == '\0') {
        strcpy(dst, "-");
    }

    return 0;
}

/* ---------- 응답 struct를 /dev/cpu_ai에 write ---------- */

static int write_cpu_ai_stats(int fd, const struct cpu_ai_stats *st)
{
    ssize_t n;
    size_t off = 0;
    const unsigned char *p = (const unsigned char *)st;

    while (off < sizeof(*st)) {
        n = write(fd, p + off, sizeof(*st) - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("write(/dev/cpu_ai)");
            return -1;
        }
        if (n == 0) {
            fprintf(stderr, "write(/dev/cpu_ai): 0 bytes written\n");
            return -1;
        }
        off += (size_t)n;
    }

    return 0;
}


static void dump_cpu_ai_stats(const struct cpu_ai_stats *st)
{
    int i;

    log_msg("---- cpu_ai_stats dump ----");
    log_msg("nr_cpus=%u nr_cpus_reported=%u", st->nr_cpus, st->nr_cpus_reported);
    log_msg("avg_util=%u busiest_cpu=%d busy_cores=%u",
            st->avg_util, st->busiest_cpu, st->busy_cores);

    for (i = 0; i < (int)st->nr_cpus_reported && i < CPU_AI_MAX_CPUS; i++) {
        log_msg("cpu%2d: rq_run=%u rq_iowait=%u util=%u",
                i,
                (unsigned)st->rq_nr_running[i],
                (unsigned)st->rq_nr_iowait[i],
                (unsigned)st->util_pct[i]);
    }
}

#define LOG_STEP(msg) \
    do { \
        fprintf(stderr, "[cpu_ai_helper] %s\n", msg); \
        fflush(stderr); \
    } while (0)

int main(int argc, char **argv)
{
    struct cpu_ai_stats st;
    char input_json[8192];
    char prompt[16384];
    char llama_out[65536];
    char result_json[8192];

    int fd;
    int ret;

    (void)argc;
    (void)argv;

    logf = fopen("/tmp/cpu_ai_helper.log", "a");
    if (!logf) {
        _exit(2);
    }
    log_msg("=== helper start ===");
    log_msg("PATH=%s", getenv("PATH"));
        fd = open("/dev/cpu_ai", O_RDWR);
    if (fd < 0) {
        log_msg("open(/dev/cpu_ai) failed: %s", strerror(errno));
        return 1;
    }
    log_msg("open ok");

    if (read_cpu_ai_stats(fd, &st) < 0) {
        log_msg("read_cpu_ai_stats failed");
        close(fd);
        return 1;
    }
    log_msg("read_cpu_ai_stats ok (nr_cpus=%u, reported=%u, avg_util=%u)",
            st.nr_cpus, st.nr_cpus_reported, st.avg_util);
    dump_cpu_ai_stats(&st);
    build_input_json(&st, input_json, sizeof(input_json));
    log_msg("build_input_json ok");

    build_prompt(input_json, prompt, sizeof(prompt));
    log_msg("build_prompt ok");

    ret = run_llama(prompt, llama_out, sizeof(llama_out));
    if (ret < 0) {
        log_msg("run_llama FAILED");
        close(fd);
        return 1;
    }
    log_msg("run_llama ok, first 80 bytes: %.80s", llama_out);

    ret = extract_json_object(llama_out, result_json, sizeof(result_json));
    if (ret < 0) {
        log_msg("extract_json_object FAILED");
        log_msg("raw llama_out (first 200): %.200s", llama_out);
        close(fd);
        return 1;
    }
    log_msg("extract_json_object ok: %s", result_json);

    ret = parse_json_result(result_json, &st);
    if (ret < 0) {
        log_msg("parse_json_result FAILED");
        log_msg("json: %s", result_json);
        close(fd);
        return 1;
    }
    log_msg("parse_json_result ok: decision=%d score=%u imb=%u hint=%d",
            st.ai_decision, st.ai_score, st.ai_imbalance, st.ai_hint_target_cpu);


    if (write_cpu_ai_stats(fd, &st) < 0) {
        log_msg("write_cpu_ai_stats FAILED");
        close(fd);
        return 1;
    }
    log_msg("write_cpu_ai_stats ok");
    log_msg("=== helper done ===");

    close(fd);
    return 0;
}
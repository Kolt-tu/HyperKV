#include "log.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/time.h>
#include <pthread.h>

int g_log_level = LOG_LEVEL_INFO;

static FILE *g_log_fp = NULL;
// 主线程和主从同步线程都会写日志，加锁保证一行日志不会被另一行插进来
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;

static const char *g_level_names[] = { "DEBUG", "INFO ", "WARN ", "ERROR" };

int log_init(int level, const char *path) {
    g_log_level = level;
    if (path && path[0]) {
        FILE *fp = fopen(path, "a");
        if (!fp) {
            fprintf(stderr, "cannot open log file '%s', log to stdout\n", path);
            g_log_fp = stdout;
            return -1;
        }
        setvbuf(fp, NULL, _IOLBF, 0);   // 行缓冲：每写一行就刷到文件，方便 tail -f 查看
        g_log_fp = fp;
    } else {
        g_log_fp = stdout;
    }
    return 0;
}

void log_write(int level, const char *file, int line, const char *fmt, ...) {
    if (!g_log_fp) g_log_fp = stdout;

    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);

    // 只保留文件名，去掉路径
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;

    pthread_mutex_lock(&g_log_mutex);
    fprintf(g_log_fp, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%s] %s:%d ",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
            tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000),
            g_level_names[level], base, line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log_fp, fmt, ap);
    va_end(ap);
    fputc('\n', g_log_fp);
    fflush(g_log_fp);
    pthread_mutex_unlock(&g_log_mutex);
}

int log_level_from_string(const char *s) {
    if (strcasecmp(s, "debug") == 0) return LOG_LEVEL_DEBUG;
    if (strcasecmp(s, "info")  == 0) return LOG_LEVEL_INFO;
    if (strcasecmp(s, "warn")  == 0 || strcasecmp(s, "warning") == 0) return LOG_LEVEL_WARN;
    if (strcasecmp(s, "error") == 0) return LOG_LEVEL_ERROR;
    return -1;
}

const char *log_level_to_string(int level) {
    static const char *names[] = { "debug", "info", "warn", "error" };
    if (level < 0 || level > 3) return "unknown";
    return names[level];
}

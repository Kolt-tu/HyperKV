#ifndef __KVS_LOG_H__
#define __KVS_LOG_H__

/*
 * 日志模块
 *   LOG_DEBUG / LOG_INFO / LOG_WARN / LOG_ERROR 四个级别
 *   级别低于配置 loglevel 的日志直接跳过：宏里先判断级别，不会去格式化字符串，
 *   所以热路径（每条命令都会走到的地方）放 LOG_DEBUG，关掉后几乎没有开销。
 *
 * 输出格式：2026-09-26 11:40:01.123 [INFO ] reactor.c:120 client connected fd=5
 */

enum {
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO  = 1,
    LOG_LEVEL_WARN  = 2,
    LOG_LEVEL_ERROR = 3,
};

extern int g_log_level;

// 日志输出到文件；path 为 NULL 或 "" 时输出到终端（stdout）
int  log_init(int level, const char *path);
void log_write(int level, const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

// 把 "debug"/"info"/"warn"/"error" 转成级别，无法识别返回 -1
int  log_level_from_string(const char *s);
const char *log_level_to_string(int level);

#define LOG_DEBUG(...) do { if (g_log_level <= LOG_LEVEL_DEBUG) log_write(LOG_LEVEL_DEBUG, __FILE__, __LINE__, __VA_ARGS__); } while (0)
#define LOG_INFO(...)  do { if (g_log_level <= LOG_LEVEL_INFO)  log_write(LOG_LEVEL_INFO,  __FILE__, __LINE__, __VA_ARGS__); } while (0)
#define LOG_WARN(...)  do { if (g_log_level <= LOG_LEVEL_WARN)  log_write(LOG_LEVEL_WARN,  __FILE__, __LINE__, __VA_ARGS__); } while (0)
#define LOG_ERROR(...) do { if (g_log_level <= LOG_LEVEL_ERROR) log_write(LOG_LEVEL_ERROR, __FILE__, __LINE__, __VA_ARGS__); } while (0)

#endif

#include "config.h"
#include "log.h"
#include "journal.h"
#include "mempool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <arpa/inet.h>

kvs_config_t g_config;

const char *config_network_to_string(int net) {
    switch (net) {
    case KVS_NET_NTYCO:   return "ntyco";
    case KVS_NET_REACTOR: return "reactor";
    case KVS_NET_URING:   return "io_uring";
    default:              return "ntyco";
    }
}

static int config_network_from_string(const char *s) {
    if (strcasecmp(s, "ntyco") == 0 || strcasecmp(s, "coroutine") == 0 || strcasecmp(s, "hook") == 0)
        return KVS_NET_NTYCO;
    if (strcasecmp(s, "reactor") == 0 || strcasecmp(s, "epoll") == 0)
        return KVS_NET_REACTOR;
    if (strcasecmp(s, "io_uring") == 0 || strcasecmp(s, "uring") == 0)
        return KVS_NET_URING;
    return -1;
}

void config_set_default(void) {
    memset(&g_config, 0, sizeof(g_config));
    strcpy(g_config.bind, "0.0.0.0");
    g_config.port = 2000;
    g_config.network = KVS_NET_NTYCO;          /* 默认使用 NtyCo 协程网络层 */
    g_config.allocator = KVS_ALLOC_JEMALLOC;   /* 默认使用 jemalloc，可切换 system / mempool / jemalloc */
    g_config.loglevel = LOG_LEVEL_INFO;
    g_config.logfile[0] = '\0';
    g_config.persistence = KVS_PERSIST_SNAPSHOT;
    strcpy(g_config.snapshot_file, "snapshot.rdb");
    strcpy(g_config.journal_file, "journal.aof");
    g_config.journal_fsync = JOURNAL_FSYNC_EVERYSEC;
    g_config.role = KVS_ROLE_MASTER;
    g_config.repl_port = 2050;
    strcpy(g_config.master_ip, "127.0.0.1");
    g_config.master_port = 2050;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    *e = '\0';
    return s;
}

static char *unquote(char *s) {
    size_t n = strlen(s);
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
        s[n - 1] = '\0';
        return s + 1;
    }
    return s;
}

static int parse_port(const char *v, int *out) {
    char *end;
    long p = strtol(v, &end, 10);
    if (*end != '\0' || p <= 0 || p > 65535) return -1;
    *out = (int)p;
    return 0;
}

static int copy_str(char *dst, size_t dstlen, const char *v) {
    if (strlen(v) >= dstlen) return -1;
    strcpy(dst, v);
    return 0;
}

static const char *config_apply(const char *key, const char *val) {
    struct in_addr addr;

    if (strcasecmp(key, "bind") == 0) {
        if (inet_pton(AF_INET, val, &addr) != 1) return "不是合法的 IPv4 地址";
        return copy_str(g_config.bind, sizeof(g_config.bind), val) ? "地址太长" : NULL;
    }
    if (strcasecmp(key, "port") == 0) {
        return parse_port(val, &g_config.port) ? "端口必须是 1~65535 的整数" : NULL;
    }
    if (strcasecmp(key, "network") == 0) {
        int net = config_network_from_string(val);
        if (net < 0) return "只能是 ntyco / reactor / io_uring";
        g_config.network = net;
        return NULL;
    }
    if (strcasecmp(key, "allocator") == 0) {
        int m = kvs_mem_mode_from_string(val);
        if (m < 0) return "只能是 system / mempool / jemalloc";
        g_config.allocator = m;
        return NULL;
    }
    if (strcasecmp(key, "loglevel") == 0) {
        int lv = log_level_from_string(val);
        if (lv < 0) return "只能是 debug / info / warn / error";
        g_config.loglevel = lv;
        return NULL;
    }
    if (strcasecmp(key, "logfile") == 0) {
        return copy_str(g_config.logfile, sizeof(g_config.logfile), val) ? "路径太长" : NULL;
    }
    if (strcasecmp(key, "persistence") == 0) {
        if (strcasecmp(val, "snapshot") == 0)     g_config.persistence = KVS_PERSIST_SNAPSHOT;
        else if (strcasecmp(val, "journal") == 0) g_config.persistence = KVS_PERSIST_JOURNAL;
        else return "只能是 snapshot / journal";
        return NULL;
    }
    if (strcasecmp(key, "snapshot_file") == 0) {
        if (!val[0]) return "不能为空";
        return copy_str(g_config.snapshot_file, sizeof(g_config.snapshot_file), val) ? "路径太长" : NULL;
    }
    if (strcasecmp(key, "journal_file") == 0) {
        if (!val[0]) return "不能为空";
        return copy_str(g_config.journal_file, sizeof(g_config.journal_file), val) ? "路径太长" : NULL;
    }
    if (strcasecmp(key, "journal_fsync") == 0) {
        int p = journal_fsync_from_string(val);
        if (p < 0) return "只能是 always / everysec / no";
        g_config.journal_fsync = p;
        return NULL;
    }
    if (strcasecmp(key, "role") == 0) {
        if (strcasecmp(val, "master") == 0)     g_config.role = KVS_ROLE_MASTER;
        else if (strcasecmp(val, "slave") == 0) g_config.role = KVS_ROLE_SLAVE;
        else return "只能是 master / slave";
        return NULL;
    }
    if (strcasecmp(key, "repl_port") == 0) {
        return parse_port(val, &g_config.repl_port) ? "端口必须是 1~65535 的整数" : NULL;
    }
    if (strcasecmp(key, "master_ip") == 0) {
        if (inet_pton(AF_INET, val, &addr) != 1) return "不是合法的 IPv4 地址";
        return copy_str(g_config.master_ip, sizeof(g_config.master_ip), val) ? "地址太长" : NULL;
    }
    if (strcasecmp(key, "master_port") == 0) {
        return parse_port(val, &g_config.master_port) ? "端口必须是 1~65535 的整数" : NULL;
    }
    return "未知的配置项";
}

int config_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "无法打开配置文件 '%s'\n", path);
        return -1;
    }

    char line[1024];
    int lineno = 0;
    int errors = 0;
    while (fgets(line, sizeof(line), fp)) {
        lineno++;
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *s = trim(line);
        if (*s == '\0') continue;

        char *key = s;
        char *val = s;
        while (*val && !isspace((unsigned char)*val)) val++;
        if (*val) *val++ = '\0';
        val = unquote(trim(val));

        const char *err = config_apply(key, val);
        if (err) {
            fprintf(stderr, "%s 第 %d 行：%s '%s' —— %s\n", path, lineno, key, val, err);
            errors++;
        }
    }
    fclose(fp);
    return errors ? -1 : 0;
}

void config_log(void) {
    LOG_INFO("config: bind=%s port=%d network=%s allocator=%s loglevel=%s logfile=%s",
             g_config.bind, g_config.port,
             config_network_to_string(g_config.network),
             kvs_mem_mode_name(g_config.allocator),
             log_level_to_string(g_config.loglevel),
             g_config.logfile[0] ? g_config.logfile : "(stdout)");
    LOG_INFO("config: persistence=%s snapshot_file=%s journal_file=%s journal_fsync=%s (flush=io_uring, load=mmap)",
             g_config.persistence == KVS_PERSIST_JOURNAL ? "journal" : "snapshot",
             g_config.snapshot_file, g_config.journal_file, journal_fsync_to_string(g_config.journal_fsync));
    if (g_config.role == KVS_ROLE_MASTER) {
        LOG_INFO("config: role=master repl_port=%d", g_config.repl_port);
    } else {
        LOG_INFO("config: role=slave master=%s:%d", g_config.master_ip, g_config.master_port);
    }
}

int config_get(const char *name, char *out, int outlen) {
    if (strcasecmp(name, "bind") == 0)          return snprintf(out, outlen, "%s", g_config.bind), 0;
    if (strcasecmp(name, "port") == 0)          return snprintf(out, outlen, "%d", g_config.port), 0;
    if (strcasecmp(name, "network") == 0)       return snprintf(out, outlen, "%s", config_network_to_string(g_config.network)), 0;
    if (strcasecmp(name, "allocator") == 0)     return snprintf(out, outlen, "%s", kvs_mem_mode_name(g_config.allocator)), 0;
    if (strcasecmp(name, "loglevel") == 0)      return snprintf(out, outlen, "%s", log_level_to_string(g_config.loglevel)), 0;
    if (strcasecmp(name, "logfile") == 0)       return snprintf(out, outlen, "%s", g_config.logfile), 0;
    if (strcasecmp(name, "persistence") == 0)   return snprintf(out, outlen, "%s", g_config.persistence == KVS_PERSIST_JOURNAL ? "journal" : "snapshot"), 0;
    if (strcasecmp(name, "snapshot_file") == 0) return snprintf(out, outlen, "%s", g_config.snapshot_file), 0;
    if (strcasecmp(name, "journal_file") == 0)  return snprintf(out, outlen, "%s", g_config.journal_file), 0;
    if (strcasecmp(name, "journal_fsync") == 0) return snprintf(out, outlen, "%s", journal_fsync_to_string(g_config.journal_fsync)), 0;
    if (strcasecmp(name, "role") == 0)          return snprintf(out, outlen, "%s", g_config.role == KVS_ROLE_SLAVE ? "slave" : "master"), 0;
    if (strcasecmp(name, "repl_port") == 0)     return snprintf(out, outlen, "%d", g_config.repl_port), 0;
    if (strcasecmp(name, "master_ip") == 0)     return snprintf(out, outlen, "%s", g_config.master_ip), 0;
    if (strcasecmp(name, "master_port") == 0)   return snprintf(out, outlen, "%d", g_config.master_port), 0;
    if (strcasecmp(name, "appendonly") == 0)    return snprintf(out, outlen, "%s", g_config.persistence == KVS_PERSIST_JOURNAL ? "yes" : "no"), 0;
    if (strcasecmp(name, "save") == 0)          return snprintf(out, outlen, "%s", ""), 0;
    return -1;
}

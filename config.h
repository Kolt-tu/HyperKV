#ifndef __KVS_CONFIG_H__
#define __KVS_CONFIG_H__

#define KVS_PERSIST_SNAPSHOT  0
#define KVS_PERSIST_JOURNAL   1

#define KVS_ROLE_MASTER  0
#define KVS_ROLE_SLAVE   1

typedef struct {
    // 网络
    char bind[64];              // 监听地址，0.0.0.0 表示所有网卡
    int  port;                  // 客户端端口

    // 日志
    int  loglevel;              // LOG_LEVEL_DEBUG / INFO / WARN / ERROR
    char logfile[256];          // 空字符串表示输出到终端

    // 持久化
    int  persistence;           // KVS_PERSIST_SNAPSHOT / KVS_PERSIST_JOURNAL
    char snapshot_file[256];
    char journal_file[256];
    int  journal_fsync;         // JOURNAL_FSYNC_ALWAYS / EVERYSEC / NO

    // 主从
    int  role;                  // KVS_ROLE_MASTER / KVS_ROLE_SLAVE
    int  repl_port;             // 主机：监听从机连接的端口
    char master_ip[64];         // 从机：主机地址
    int  master_port;           // 从机：主机的 repl_port
} kvs_config_t;

extern kvs_config_t g_config;

// 填入默认值
void config_set_default(void);
// 读取配置文件，出错时打印"第几行、哪里错"并返回 -1
int  config_load(const char *path);
// 启动时把最终生效的配置打印到日志
void config_log(void);
// 按名字取配置值（给 CONFIG GET 命令用），找不到返回 -1
int  config_get(const char *name, char *out, int outlen);

#endif

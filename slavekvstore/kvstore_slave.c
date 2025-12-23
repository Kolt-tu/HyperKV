#include "kvstore.h"

// 复用主机的全局KV存储结构（保持与主机一致）
#if ENABLE_ARRAY
kvs_array_t global_array = {0};
#endif
#if ENABLE_RBTREE
kvs_rbtree_t global_rbtree = {0};
#endif
#if ENABLE_HASH
kvs_hash_t global_hash = {0};
#endif
#if ENABLE_SKIPTABLE
kvs_skiptable_t global_skiptable = {0};
#endif



void *kvs_malloc(size_t size){
    return malloc(size);
}

void kvs_free(void *ptr){
    return free(ptr);
}


const char *command[] = {
    "SET","GET","DEL","MOD","EXIST","SAVE","LOAD",//要加逗号一直之找不到错。。。
    "RSET","RGET","RDEL","RMOD","REXIST",
    "HSET","HGET","HDEL","HMOD","HEXIST",
    "SSET","SGET","SDEL","SMOD","SEXIST"
};

const char *response[]={

};
//枚举自动赋值：枚举常量默认从 0 开始递增，无需手动写数字（避免重复 / 写错）；
enum{
    KVS_CMD_START=0,
    //array
    KVS_CMD_SET = KVS_CMD_START,
    KVS_CMD_GET,
    KVS_CMD_DEL,
    KVS_CMD_MOD,
    KVS_CMD_EXIST,
    KVS_CMD_SAVE,
    KVS_CMD_LOAD,
    //rbtree
    KVS_CMD_RSET,
    KVS_CMD_RGET,
    KVS_CMD_RDEL,
    KVS_CMD_RMOD,
    KVS_CMD_REXIST,
    //hash
    KVS_CMD_HSET,
    KVS_CMD_HGET,
    KVS_CMD_HDEL,
    KVS_CMD_HMOD,
    KVS_CMD_HEXIST,
    //skiptable
    KVS_CMD_SSET,
    KVS_CMD_SGET,
    KVS_CMD_SDEL,
    KVS_CMD_SMOD,
    KVS_CMD_SEXIST,
    KVS_CMD_COUNT,
};

int kvs_split_tokens(char *msg, char *tokens[]) {
    if (msg == NULL || tokens == NULL) {
        return -1;
    }

    // 只移除命令行末尾的 \r\n（而非所有），保留内容中的 \r\n
    size_t len = strlen(msg);
    while (len > 0 && (msg[len-1] == '\r' || msg[len-1] == '\n')) {
        msg[len-1] = '\0'; // 移除末尾换行符
        len--;
    }
    if (len == 0) {
        return 0; // 空命令
    }
    // 分割命令（SET）
    char *cmd_end = strchr(msg, ' ');
    if (cmd_end == NULL) {
        tokens[0] = msg;
        return 1; // 只有命令，无参数
    }
    *cmd_end = '\0';
    tokens[0] = msg;

    // 分割 key（从第一个空格后开始，到第二个空格前）
    char *key_start = cmd_end + 1;
    char *key_end = strchr(key_start, ' ');
    if (key_end == NULL) {
        tokens[1] = key_start;
        return 2; // 只有命令和 key，无 value（不符合 SET 格式，但兼容其他命令）
    }
    *key_end = '\0';
    tokens[1] = key_start;

    // 分割 value（key 后的所有内容，包含其中的 \r\n）
    tokens[2] = key_end + 1;
    return 3; // SET 命令固定返回 3 个 token
}

/**
 * 转义特殊字符：\r→\\r，\n→\\n，\→\\\
 * @param src 源字符串
 * @param dst 目标缓冲区
 * @param dst_len 目标缓冲区长度
 * @return 转义后的字符串长度，失败返回-1
 */
int escape_special_chars(const char *src, char *dst, size_t dst_len) {
    if (!src || !dst || dst_len == 0) return -1;

    size_t src_idx = 0, dst_idx = 0;
    while (src[src_idx] != '\0' && dst_idx < dst_len - 1) {
        switch (src[src_idx]) {
            case '\r':
                dst[dst_idx++] = ESCAPE_CHAR;
                dst[dst_idx++] = ESCAPE_R;
                break;
            case '\n':
                dst[dst_idx++] = ESCAPE_CHAR;
                dst[dst_idx++] = ESCAPE_N;
                break;
            case ESCAPE_CHAR:
                dst[dst_idx++] = ESCAPE_CHAR;
                dst[dst_idx++] = ESCAPE_ESC;
                break;
            default:
                dst[dst_idx++] = src[src_idx];
                break;
        }
        src_idx++;
    }
    dst[dst_idx] = '\0';
    return dst_idx;
}

/**
 * 还原特殊字符：\\r→\r，\\n→\n，\\\\→\
 * @param src 转义后的字符串
 * @param dst 目标缓冲区
 * @param dst_len 目标缓冲区长度
 * @return 还原后的字符串长度，失败返回-1
 */
int unescape_special_chars(const char *src, char *dst, size_t dst_len) {
    if (!src || !dst || dst_len == 0) return -1;

    size_t src_idx = 0, dst_idx = 0;
    while (src[src_idx] != '\0' && dst_idx < dst_len - 1) {
        if (src[src_idx] == ESCAPE_CHAR && src[src_idx+1] != '\0') {
            switch (src[src_idx+1]) {
                case ESCAPE_R:
                    dst[dst_idx++] = '\r';
                    src_idx += 2;
                    break;
                case ESCAPE_N:
                    dst[dst_idx++] = '\n';
                    src_idx += 2;
                    break;
                case ESCAPE_ESC:
                    dst[dst_idx++] = ESCAPE_CHAR;
                    src_idx += 2;
                    break;
                default:
                    // 非标准转义，保留原字符
                    dst[dst_idx++] = src[src_idx];
                    src_idx++;
                    break;
            }
        } else {
            dst[dst_idx++] = src[src_idx];
            src_idx++;
        }
    }
    dst[dst_idx] = '\0';
    return dst_idx;
}

//snapshot
//.rdb.tmp格式标识(Redis 等键值存储中快照文件的常用后缀) + 状态标识(临时文件)
//内存数据写到磁盘里(备份)
int per_save_snapshot(void){
   FILE *fp = fopen("snapshot.rdb.tmp", "w");
   if(!fp) {
      perror("open snapshot.txt");
      return -1;
   }
   //fprintf(fp, " KVS persistence snapshot \n");
   #if ENABLE_ARRAY
   for (int i = 0; i < global_array.total; i++){
      if (global_array.table[i].key){
         fprintf(fp,"SET %s %s\n", global_array.table[i].key, global_array.table[i].value);
      }
   }
   #endif 
   #if ENABLE_RBTREE
   void save_rbtree_node(rbtree_node *node,kvs_rbtree_t *T, FILE *FP){  // 嵌套定义错误
      if (node == T->nil) return;
      save_rbtree_node(node -> left, T, fp);  // 参数FP写成fp，大小写不一致
      if (node->key){
         fprintf(fp, "RSET %s %s \n", node->key, (char*)node -> value);
      save_rbtree_node(node->right, T, fp);  // 花括号不匹配，少了}
      }
      save_rbtree_node(global_rbtree.root, &global_rbtree, fp);  // 递归调用位置错误（应在函数外调用）
   }
   #endif
   #if ENABLE_HASH
   for (int i=0; i<global_hash.max_slots; i++){
      hashnode_t *node = global_hash.nodes[i];
      while (node){
         fprintf(fp,"HSET %s %s\n", node->key, node->value);
         node = node->next;
      }
   }
   #endif
   fflush(fp);//将用户态缓冲区数据刷到内核缓冲区；
   fsync(fileno(fp));//强制内核将数据刷到磁盘（保证物理存储，避免断电丢失）；
   fclose(fp);//关闭临时文件；
   rename("snapshot.rdb.tmp", "snapshot.txt");//原子重命名临时文件为最终快照文件（snapshot.txt）
   return 0;
}
//kvstore启动时，会自动调用它，把磁盘文件数据内容加载内存中(恢复)
int per_load_snapshot(void){
   FILE *fp = fopen("snapshot.txt", "r");
   if (!fp) return -1;

   char line[1024];
   while (fgets(line, sizeof(line), fp)){
      char *tokens[3] = {0};
      int count = kvs_split_tokens(line, tokens);
      if (count < 3 || tokens[0] == NULL || tokens[1] == NULL || tokens[2] == NULL) {
       printf("Skip invalid line: %s\n", line); // 调试打印
       continue;
}

      char *cmd = tokens[0];
      char *key = tokens[1];
      char *value = tokens[2];

   #if ENABLE_ARRAY
      if (strcmp(cmd, "SET") == 0)   kvs_array_set(&global_array, key, value);
   #endif
   #if ENABLE_RBTREE
      if (strcmp(cmd, "RSET") == 0)  kvs_rbtree_set(&global_rbtree, key, value);
   #endif
   #if ENABLE_HASH
      if (strcmp(cmd, "HSET") == 0)  kvs_hash_set(&global_hash, key, value);
   #endif
   }

   fclose(fp);
   return 0;
}


//journal

static FILE *journal_fp = NULL;
void journal_init(){
   journal_fp = fopen("journal_slave.txt","ab+");
   if(!journal_fp){
      perror("journal_slave.txt");
      exit(1);
   }
}
// 构造 RESP 格式命令（数组+批量字符串）
static int build_resp_command(const char *op, const char *key, const char *value, char *resp_buf, size_t buf_len) {
    if (!op || !key || !resp_buf || buf_len == 0) return -1;
    // 2. 确定 RESP 数组元素个数（op + key + [value]）
    int arr_len = (value) ? 3 : 2;
    // 3. 构造各部分长度（批量字符串长度=转义后长度）
    int op_len = strlen(op);
    int key_len = strlen(key);
    int val_len = (value) ? strlen(value) : 0;
    // // 1. 转义 key/value（保留特殊字符，符合 RESP 协议）
    // char escaped_key[MAX_LINE_LEN] = {0};
    // char escaped_value[MAX_LINE_LEN] = {0};
    // int key_len = escape_special_chars(key, escaped_key, sizeof(escaped_key));
    // int val_len = (value) ? escape_special_chars(value, escaped_value, sizeof(escaped_value)) : 0;
    // if (key_len < 0 || (value && val_len < 0)) return -2;


    // 4. 按 RESP 格式拼接（*arr_len\r\n$op_len\r\nop\r\n$key_len\r\nkey\r\n[value部分]）
    int written = 0;
    // 数组头部   buf_len 是缓冲区resp_buf的总大小
    written += snprintf(resp_buf + written, buf_len - written, "*%d\r\n", arr_len);
    // 命令（op）：批量字符串
    written += snprintf(resp_buf + written, buf_len - written, "$%d\r\n%s\r\n", op_len, op);
    // key：批量字符串
    written += snprintf(resp_buf + written, buf_len - written, "$%d\r\n%s\r\n", key_len, key);
    // value（可选）：批量字符串
    if (value) {
        written += snprintf(resp_buf + written, buf_len - written, "$%d\r\n%s\r\n", val_len, value);
    }

    return (written < buf_len) ? written : -3;  // 确保不溢出
}

// 修改后的 journal_append：存储+广播 RESP 格式命令
void journal_append(const char *op, const char *key, const char *value) {
    if (!key || key[0] == '\0') return;
    if (!journal_fp) journal_init();

    // 1. 构造 RESP 格式命令
    char resp_buf[MAX_LINE_LEN * 2] = {0};  // 足够容纳 RESP 格式
    int resp_len = build_resp_command(op, key, value, resp_buf, sizeof(resp_buf));
    if (resp_len < 0) {
        fprintf(stderr, "journal_append: build RESP command failed (code: %d)\n", resp_len);
        return;
    }

    // 2. 写入本地 journal.txt（存储 RESP 格式）
    fwrite(resp_buf, 1, resp_len, journal_fp);
    fflush(journal_fp);
    fsync(fileno(journal_fp));
    //printf("Journal saved RESP command: %s", resp_buf);  // 调试用
}
/*
// Append operation to journal with proper escaping for special characters
void journal_append(const char *op,const char *key,const char *value){
   if(!journal_fp) journal_init();
   if(!key || key[0] == '\0') return ;

     // 定义转义缓冲区（足够容纳转义后的内容）
    char escaped_key[MAX_LINE_LEN] = {0};
    char escaped_value[MAX_LINE_LEN] = {0};

    // 转义key
    if (escape_special_chars(key, escaped_key, sizeof(escaped_key)) < 0) {
        fprintf(stderr, "journal_append: escape key failed\n");
        return ;
    }
   if(value){
      if (escape_special_chars(value, escaped_value, sizeof(escaped_value)) < 0) {
            fprintf(stderr, "journal_append: escape value failed\n");
            return ;
        }
      fprintf(journal_fp, "%s %s %s\n", op, escaped_key, escaped_value);
   }else{
      fprintf(journal_fp,"%s %s\n", op, escaped_key);
   }

   // 强制刷新缓冲区到内核，确保数据不滞留内存
    fflush(journal_fp); 
    // 强制内核将数据刷到物理磁盘，防止断电丢失
    fsync(fileno(journal_fp));
}
*/
int journal_replay(void){
   FILE *fp = fopen("journal.txt", "rb");
   if(!fp){
      perror("journal.txt");
      exit(1);
   }

   char line[1024];
   //循环读直到末尾
   while(fgets(line, sizeof(line), fp)){
      char *tokens[3] = {0};
      int count = kvs_split_tokens(line, tokens);
      if(count < 2) continue;

      char *op = tokens[0];
      char *key = tokens[1];
      char *value = tokens[2];
      
      // 定义转义缓冲区（足够容纳转义后的内容）
      char escaped_key[MAX_LINE_LEN] = {0};
      char escaped_value[MAX_LINE_LEN] = {0};

      // 转义key
      if (escape_special_chars(key, escaped_key, sizeof(escaped_key)) < 0) {
        fprintf(stderr, "journal_append: escape key failed\n");
        return -1;
      }
      if(strcmp(op, "SET") == 0 && value){
        kvs_array_set(&global_array, escaped_key, value);
      } else if(strcmp(op, "MOD") == 0 && value){
        kvs_array_mod(&global_array ,key, value);
      } else if(strcmp(op, "DEL") == 0){
        kvs_array_del(&global_array ,key);
      }
   }
   return 0;
}


static char *load_chunked_value(char *key) {
    char *str = kvs_array_get(&global_array, key);//判断是不是短篇，是短篇直接取
    if(str != NULL) return str;
    char meta_key[15];
    snprintf(meta_key, sizeof(meta_key), "%s#meta", key);
    char *meta_val = kvs_array_get(&global_array, meta_key);
    if (!meta_val) return NULL;
 
    int chunks = atoi(meta_val);
    char *result = malloc(chunks * CHUNK_SIZE + 1);
    result[0] = '\0';
 
    char subkey[15];
    for (int i = 0; i < chunks; i++) {
        snprintf(subkey, sizeof(subkey), "%s#%d", key, i);
        char *chunk = kvs_array_get(&global_array, subkey);
        if (chunk) strcat(result, chunk);
    }
    return result;
}

static int save_chunked_value(char *key, char *value) {
   char *str = load_chunked_value(key);
   if(str != NULL) return 1;
    int len = strlen(value);
    int kvs_ret = 0;
    int chunks = (len + CHUNK_SIZE - 1) / CHUNK_SIZE;
    if (chunks <= 1){//判断是不是短篇
        kvs_ret = kvs_array_set(&global_array, key, value);
        journal_append("SET", key, value);
        return kvs_ret;
    }
    //长篇
    char subkey[15];
    char chunkbuf[CHUNK_SIZE + 1];
    
    for (int i = 0; i < chunks; i++) {
        snprintf(subkey, sizeof(subkey), "%s#%d", key, i);
        int start = i * CHUNK_SIZE;
        int size = (len - start > CHUNK_SIZE) ? CHUNK_SIZE : (len - start);
        strncpy(chunkbuf, value + start, size);
        chunkbuf[size] = '\0';
        kvs_ret = kvs_array_set(&global_array, subkey, chunkbuf);
        journal_append("SET", subkey, chunkbuf);
    }
 
    snprintf(subkey, sizeof(subkey), "%s#meta", key);
    char meta[5];
    sprintf(meta, "%d", chunks);
    kvs_ret = kvs_array_set(&global_array, subkey, meta);
    journal_append("SET", subkey, meta);
    return kvs_ret ;
}


static void delete_chunked_value(const char *key) {
    char meta_key[512];
    snprintf(meta_key, sizeof(meta_key), "%s#meta", key);
    char *meta_val = kvs_array_get(&global_array, meta_key);
    if (!meta_val) return;
 
    int chunks = atoi(meta_val);
    char subkey[512];
    for (int i = 0; i < chunks; i++) {
        snprintf(subkey, sizeof(subkey), "%s#%d", key, i);
        kvs_array_del(&global_array, subkey);
        journal_append("DEL", subkey, "");
    }
    kvs_array_del(&global_array, meta_key);
    journal_append("DEL", meta_key, "");
}

//SET key value
//tokens[0]:SET
//tokens[1]:key
//tokens[2]:value

int kvs_protocol_filter(char *tokens[],int count,char *response){
   if(tokens==NULL||count==0||response==NULL) return -1;
   int cmd=KVS_CMD_START;
   for(cmd=KVS_CMD_START;cmd<KVS_CMD_COUNT;cmd++){
       if ( strcmp(tokens[0],command[cmd]) == 0){
        break;
       }
    }
   int ret = 0;
   int kv_ret=0;

   char *key = tokens[1];
   char *value = tokens[2];
   char *result = NULL;
   char escaped_result[MAX_LINE_LEN] = {0};
   switch(cmd){
#if ENABLE_ARRAY
    case KVS_CMD_SET:
         kv_ret = kvs_array_set(&global_array ,key, value);
         journal_append("SET", key, value);
         //kv_ret = save_chunked_value(key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"key EXIST\r\n");//key已存在
         }
         break;
    case KVS_CMD_GET:
        result = kvs_array_get(&global_array ,key);
         if (result == NULL){
            ret=sprintf(response,"NO EXIST\r\n");
         } else {
            if (escape_special_chars(result, escaped_result, sizeof(escaped_result)) < 0) {
            return -1;
            }
            ret=sprintf(response,"%s\r\n",escaped_result);
         }
         break;
    case KVS_CMD_DEL:
         kv_ret = kvs_array_del(&global_array ,key);
         journal_append("DEL", key, NULL);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_MOD:
         kv_ret = kvs_array_mod(&global_array, key, value);
         journal_append("MOD", key, value);
         if (kv_ret < 0) {
             ret = sprintf(response, "ERROR\r\n");
         } else if (kv_ret == 0) {
             ret = sprintf(response, "OK\r\n");
         } else {
             ret = sprintf(response, "NO EXIST\r\n");
         }
         break;
    case KVS_CMD_EXIST:
        kv_ret = kvs_array_exist(&global_array ,key);
         if (kv_ret == 0 ){
            ret=sprintf(response,"EXIST\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
#endif
   // Rbtree
#if ENABLE_RBTREE
    case KVS_CMD_RSET:
         kv_ret = kvs_rbtree_set(&global_rbtree ,key, value);
         journal_append("RSET", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"key EXIST\r\n");
         }
         break;
    case KVS_CMD_RGET:
        result = kvs_rbtree_get(&global_rbtree ,key);
         if (result == NULL){
            ret=sprintf(response,"NO EXIST\r\n");
         } else {
            if (escape_special_chars(result, escaped_result, sizeof(escaped_result)) < 0) {
            return -1;
            }
            ret=sprintf(response,"%s\r\n",result);
         }
         break;
    case KVS_CMD_RDEL:
         kv_ret = kvs_rbtree_del(&global_rbtree ,key);
         journal_append("RDEL", key, NULL);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_RMOD:
         kv_ret = kvs_rbtree_mod(&global_rbtree, key, value);
         journal_append("RMOD", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_REXIST:
        kv_ret = kvs_rbtree_exist(&global_rbtree ,key);
         if (kv_ret == 0 ){
            ret=sprintf(response,"EXIST\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
#endif
//hash
#if ENABLE_HASH
    case KVS_CMD_HSET:
         kv_ret = kvs_hash_set(&global_hash ,key, value);
         journal_append("HSET", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"key EXIST\r\n");
         }
         break;
    case KVS_CMD_HGET:
        {
        char *result = kvs_hash_get(&global_hash ,key);
         if (result == NULL){ 
            ret=sprintf(response,"NO EXIST\r\n");
         } else {
            if (escape_special_chars(result, escaped_result, sizeof(escaped_result)) < 0) {
            return -1;
            }
            ret=sprintf(response,"%s\r\n",result);
         }
         break;
         }
    case KVS_CMD_HDEL:
         kv_ret = kvs_hash_del(&global_hash ,key);
         journal_append("HDEL", key, NULL);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_HMOD:
         kv_ret = kvs_hash_mod(&global_hash, key, value);
         journal_append("HMOD", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_HEXIST:
        kv_ret = kvs_hash_exist(&global_hash ,key);
        if (kv_ret == 0 ){
           ret=sprintf(response,"EXIST\r\n");
        } else {
           ret=sprintf(response,"NO EXIST\r\n");
        }
        break;
#endif
//skiptable
#if ENABLE_SKIPTABLE
    case KVS_CMD_SSET:
         kv_ret = kvs_skiptable_set(&global_skiptable ,key, value);
         journal_append("SSET", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"key EXIST\r\n");
         }
         break;
    case KVS_CMD_SGET:
        {
        char *result = kvs_skiptable_get(&global_skiptable ,key);
         if (result == NULL){ 
            ret=sprintf(response,"NO EXIST\r\n");
         } else {
            if (escape_special_chars(result, escaped_result, sizeof(escaped_result)) < 0) {
            return -1;
            }
            ret=sprintf(response,"%s\r\n",result);
         }
         break;
         }
    case KVS_CMD_SDEL:
         kv_ret = kvs_skiptable_del(&global_skiptable ,key);
         journal_append("SDEL", key, NULL);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_SMOD:
         kv_ret = kvs_skiptable_mod(&global_skiptable, key, value);
         journal_append("SMOD", key, value);
         if (kv_ret < 0){
            ret=sprintf(response,"ERROR\r\n");
         } else if (kv_ret == 0){
            ret=sprintf(response,"OK\r\n");
         } else {
            ret=sprintf(response,"NO EXIST\r\n");
         }
         break;
    case KVS_CMD_SEXIST:
        kv_ret = kvs_skiptable_exist(&global_skiptable ,key);
        if (kv_ret == 0 ){
           ret=sprintf(response,"EXIST\r\n");
        } else {
           ret=sprintf(response,"NO EXIST\r\n");
        }
        break;
#endif
//snapshot
    case KVS_CMD_SAVE:{
    //   if (!g_res_mode) kv_ret = per_save_snapshot();
    //   else kv_ret = 0;
    //      if(kv_ret == 0) {
    //         ret=sprintf(response,"SAVE OK\r\n");
    //      }else {
    //         ret=sprintf(response,"SAVE ERROR\r\n");
    //      }
    //      break;
         }
    case KVS_CMD_LOAD:{
    //   if (!g_res_mode)  kv_ret = per_load_snapshot();
    //   else  kv_ret = journal_replay();   //journal
    //      if(kv_ret == 0) {
    //         ret=sprintf(response,"LOAD OK\r\n");
    //      }else {
    //         ret=sprintf(response,"LOAD ERROR\r\n");
    //      }
    //      break;
         }
   default:
        ret=sprintf(response,"UNKNOWN COMMAND\r\n");
        break;
   }
   return ret;
}



// -------------------------- RESP协议解析辅助函数 --------------------------
// 1. 跳过空白字符（仅跳过请求开头的空白，不处理内容内的空白）
static const char* resp_skip_whitespace(const char *p, const char *end) {
    while (p < end && isspace((unsigned char)*p)) p++;
    return p;
}

// 2. 解析整数（如*3、$5中的数字），返回数字，p移动到\r\n之后
static int resp_parse_int(const char **p, const char *end, int *out_num) {
    *p = resp_skip_whitespace(*p, end);
    if (*p >= end || !isdigit((unsigned char)**p)) {
        return -1;  // 不是数字，格式错误
    }

    int num = 0;
    while (*p < end && isdigit((unsigned char)**p)) {
        num = num * 10 + (**p - '0');
        (*p)++;
    }

    // 必须以\r\n结尾
    if (*p + 1 >= end || **p != '\r' || *(*p+1) != '\n') {
        return -2;  // 缺少\r\n分隔符
    }
    *p += 2;  // 跳过\r\n
    *out_num = num;
    return 0;
}

// 3. 解析批量字符串（$开头），返回内容指针（需用户自行管理内存）
static int resp_parse_bulk_string(const char **p, const char *end, char *out_buf, int max_buf_len) {
    *p = resp_skip_whitespace(*p, end);
    if (*p >= end || **p != '$') {
        return -1;  // 不是批量字符串
    }
    (*p)++;  // 跳过$

    // 解析长度
    int len;
    if (resp_parse_int(p, end, &len) != 0) {
        return -2;  // 长度解析失败
    }
    if (len < 0 || len >= max_buf_len) {
        return -3;  // 长度无效或超过缓冲区
    }

    // 读取内容（包含特殊字符）
    if (*p + len > end) {
        return -4;  // 内容长度不足
    }
    memcpy(out_buf, *p, len);
    out_buf[len] = '\0';  // 加字符串结束符
    *p += len;

    // 跳过结尾的\r\n
    if (*p + 1 >= end || **p != '\r' || *(*p+1) != '\n') {
        return -5;  // 缺少结尾\r\n
    }
    *p += 2;
    return len;  // 返回实际内容长度
}

// 4. 解析RESP数组（*开头，对应命令）
static int resp_parse_array(const char **p, const char *end, char *cmd_bufs[], int max_cmd_count, int max_buf_len) {
    *p = resp_skip_whitespace(*p, end);
    if (*p >= end || **p != '*') {
        return -1;  // 不是数组，或已到末尾
    }
    (*p)++;  // 跳过*

    // 解析数组长度（命令的元素个数）
    int arr_len;
    if (resp_parse_int(p, end, &arr_len) != 0) {
        return -2;
    }
    if (arr_len <= 0 || arr_len > max_cmd_count) {
        return -3;  // 数组长度无效
    }

    // 逐个解析数组元素（每个元素是批量字符串）
    for (int i = 0; i < arr_len; i++) {
        if (resp_parse_bulk_string(p, end, cmd_bufs[i], max_buf_len) < 0) {
            return -4 - i;  // 第i个元素解析失败
        }
    }
    return arr_len;  // 返回数组元素个数（命令参数个数）
}

// -------------------------- 改造后的kvs_protocol函数（支持多条命令） --------------------------
int kvs_protocol(char *msg, int length, char *response) {
    if (!msg || !response || length <= 0 ) {
        return -1;
    }
    const char *p = msg;
    const char *msg_end = msg + length;
    int total_written = 0;  // 记录最终响应已写入的长度

    // 为命令元素分配缓冲区（支持特殊字符）
    char cmd_elements[KVS_MAX_TOKENS][MAX_MULTI_LINE];
    char *cmd_tokens[KVS_MAX_TOKENS];
    for (int i = 0; i < KVS_MAX_TOKENS; i++) {
        cmd_tokens[i] = cmd_elements[i];
        memset(cmd_elements[i], 0, MAX_MULTI_LINE); // 初始化缓冲区
    }

    // -------------------------- 循环解析多条RESP命令 --------------------------
    while (p < msg_end) {
        // 跳过命令间的空白字符（如多条命令间的空格、换行）
        p = resp_skip_whitespace(p, msg_end);
        if (p >= msg_end) break; // 已到消息末尾，退出循环

        // 解析单条RESP数组命令
        memset(cmd_elements, 0, sizeof(cmd_elements)); // 清空命令缓冲区
        int cmd_count = resp_parse_array(&p, msg_end, cmd_tokens, KVS_MAX_TOKENS, MAX_MULTI_LINE);

        // 处理单条命令解析失败
        if (cmd_count <= 0) {
            char err_msg[256] = {0};
            sprintf(err_msg, "-ERROR: invalid RESP format (code: %d)\r\n", cmd_count);
            // 安全拼接错误信息到最终响应
            int written = sprintf(response + total_written, "%s", err_msg);
            total_written += written;
            // 跳过当前错误的命令内容，避免死循环（简单处理：移动指针到下一个*或末尾）
            while (p < msg_end && *p != '*') p++;
            continue;
        }

        // -------------------------- 执行单条命令 --------------------------
        char single_resp[MAX_MULTI_LINE] = {0};
        kvs_protocol_filter(cmd_tokens, cmd_count, single_resp);

        // -------------------------- 拼接单条命令结果到最终响应 --------------------------
        int written = sprintf(response + total_written, "%s", single_resp);
        total_written += written;
    }

    return total_written; // 返回最终响应的总长度
}


int init_kvengine(void){
#if ENABLE_ARRAY
    memset(&global_array, 0, sizeof(kvs_array_t));
    kvs_array_create(&global_array);
#endif
    
#if ENABLE_RBTREE
    memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
    kvs_rbtree_create(&global_rbtree);
#endif

#if ENABLE_HASH
    memset(&global_hash, 0, sizeof(kvs_hash_t));
    kvs_hash_create(&global_hash);
#endif

#if ENABLE_SKIPTABLE
    memset(&global_skiptable, 0, sizeof(kvs_skiptable_t));
    kvs_skiptable_create(&global_skiptable);
#endif
    return 0;
}

int dest_kvengine(void){
#if ENABLE_ARRAY
    kvs_array_destory(&global_array);
#endif
#if ENABLE_RBTREE
    kvs_rbtree_destory(&global_rbtree);
#endif
#if ENABLE_HASH
    kvs_hash_destory(&global_hash);
#endif
#if ENABLE_SKIPTABLE
    kvs_skiptable_destroy(&global_skiptable);
#endif  
}

// 连接主机
int connect_to_master(int master_port) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("socket create failed");
        return -1;
    }

    struct sockaddr_in master_addr;
    memset(&master_addr, 0, sizeof(master_addr));
    master_addr.sin_family = AF_INET;
    master_addr.sin_port = htons(master_port);
    if (inet_pton(AF_INET, MASTER_IP, &master_addr.sin_addr) <= 0) {
        perror("invalid master IP");
        close(sockfd);
        return -1;
    }

    // 连接主机
    if (connect(sockfd, (struct sockaddr*)&master_addr, sizeof(master_addr)) < 0) {
        perror("connect to master failed");
        close(sockfd);
        return -1;
    }
    printf("Connected to master at %s:%d\n", MASTER_IP, master_port);
    return sockfd;
}

// 初始同步：从主机加载快照或日志（复用主机的LOAD逻辑）
int initial_sync(int sockfd) {
    // 向主机发送同步请求（例如请求发送快照）
    const char* sync_req = "SYNC\r\n";
    if (send(sockfd, sync_req, strlen(sync_req), 0) < 0) {
        perror("send sync request failed");
        return -1;
    }
    //第一次接收
    // // 接收主机的快照数据（简化逻辑：假设主机返回快照内容）
    // char buf[BUF_SIZE] = {0};
    // ssize_t n = recv(sockfd, buf, BUF_SIZE-1, 0);
    // if (n <= 0) {
    //     perror("recv snapshot failed");
    //     return -1;
    // }
    // buf[n] = '\0';
    
    // // 将快照数据写入本地文件并加载（复用主机的per_load_snapshot）
    // FILE* fp = fopen("slave_snapshot.txt", "ab+");
    // if (!fp) {
    //     perror("create slave snapshot file failed");
    //     return -1;
    // }

    // 加载快照到本地KV存储
    // if (per_load_snapshot() != 0) {
    //     fprintf(stderr, "initial sync load snapshot failed\n");
    //     return -1;
    // }

    // FILE* fp = fopen("snapshot_slave.txt", "ab+");

    // fwrite(buf, 1, n, fp);
    // fclose(fp);
    printf("Initial sync completed\n");
    return 0;
}


// 实时同步：接收主机的操作命令并执行（复用主机的协议解析和执行逻辑）
void realtime_sync(int sockfd) {
    char recv_buf[BUF_SIZE] = {0};
    char response[BUF_SIZE] = {0};  // 从机执行结果（可忽略或返回给主机）

    while (1) {
        // 接收主机发送的命令（RESP协议格式，与客户端请求一致）
        ssize_t n = recv(sockfd, recv_buf, BUF_SIZE-1, 0);
        if (n <= 0) {
            perror("recv from master failed (reconnecting...)");
            sleep(1);
            break;  // 断开连接，触发重连
        }
        recv_buf[n] = '\0';

        // 解析并执行命令（复用主机的kvs_protocol逻辑）
        // 从机只需要执行命令，不需要返回给客户端，故response可忽略
        kvs_protocol(recv_buf, n, response);
        printf("%s",response);
    }
}



int main(int argc, char* argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <master_port>\n", argv[0]);
        return 1;
    }
    int master_port = atoi(argv[1]);

    // 初始化KV引擎（与主机一致）
    init_kvengine();

    // 主从同步循环（断开后自动重连）
    while (1) {
        int sockfd = connect_to_master(master_port);
        if (sockfd < 0) {
            sleep(1);
            continue;
        }

        // 初始同步（加载主机现有数据）
        if (initial_sync(sockfd) != 0) {
            close(sockfd);
            sleep(1);
            continue;
        }

        // 实时同步（接收并执行主机新操作）
        realtime_sync(sockfd);
        close(sockfd);
    }

    return 0;
}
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
int g_res_mode = 1;  

bool flag_load = false;
bool flag_article = false;
bool flag_multi = false;

void *kvs_malloc(size_t size){
    return malloc(size);
}
void kvs_free(void *ptr){
    return free(ptr);
}


const char *command[] = {
    "SET","GET","DEL","MOD","EXIST",//要加逗号一直之找不到错。。。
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
// 构造 RESP 格式命令（数组+批量字符串）
static int build_resp_command(const char *op, const char *key, const char *value, char *resp_buf, size_t buf_len) {
    if (!op || !key || !resp_buf || buf_len == 0) return -1;
    // 确定 RESP 数组元素个数（op + key + [value]）
    int arr_len = (value) ? 3 : 2;
    // 构造各部分长度（批量字符串长度=转义后长度）
    int op_len = strlen(op);
    int key_len = strlen(key);
    int val_len = (value) ? strlen(value) : 0;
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

static int escape_special_chars(const char *src, char *dest, size_t dest_len) {
    // 入参合法性检查
    if (src == NULL || dest == NULL || dest_len == 0) {
        fprintf(stderr, "escape_special_chars: invalid params\n");
        return -1;
    }

    size_t src_idx = 0;  // 原字符串索引
    size_t dest_idx = 0; // 目标缓冲区索引
    while (src[src_idx] != '\0' && dest_idx < dest_len - 1) { // 留1字节存'\0'
        switch (src[src_idx]) {
            // 转义回车符：\r → \\r
            case '\r':
                dest[dest_idx++] = '\\';
                dest[dest_idx++] = 'r';
                break;
            // 转义换行符：\n → \\n
            case '\n':
                dest[dest_idx++] = '\\';
                dest[dest_idx++] = 'n';
                break;
            // 转义反斜杠：\ → \\
            case '\\':
                dest[dest_idx++] = '\\';
                dest[dest_idx++] = '\\';
                break;
            // 其他字符直接拷贝
            default:
                dest[dest_idx++] = src[src_idx];
                break;
        }
        src_idx++;
    }

    // 检查缓冲区是否溢出
    if (src[src_idx] != '\0' && dest_idx >= dest_len - 1) {
        fprintf(stderr, "escape_special_chars: dest buffer overflow\n");
        return -1;
    }

    // 添加字符串结束符
    dest[dest_idx] = '\0';
    return (int)dest_idx; // 返回转义后的有效长度
}
//snapshot
int per_save_snapshot(void){
   FILE *snapshot_fp = fopen("snapshot_slave.txt", "wb");//以二进制覆盖写
   if(!snapshot_fp) {
      perror("open snapshot_slave.txt");
      return -1;
   }
   char resp_buf[MAX_SINGLE_LINE] = {0};  // 足够容纳 RESP 格式

   #if ENABLE_ARRAY
   for (int i = 0; i < global_array.total; i++){
      memset(resp_buf, 0, sizeof(resp_buf));
      if (global_array.table[i].key){
         int resp_len = build_resp_command("SET", global_array.table[i].key, global_array.table[i].value, resp_buf, sizeof(resp_buf));
         fwrite(resp_buf, 1, resp_len, snapshot_fp);
      }
   }
   #endif 
   #if ENABLE_RBTREE
   // 红黑树节点遍历回调函数：将节点写入快照
  
    auto void rbtree_save_node(rbtree_node *node, FILE *fp, char *resp_buf, size_t buf_len) {
        if (node == global_rbtree.nil) return;
        memset(resp_buf, 0, buf_len);
        // 使用红黑树对应的RSET命令构建RESP格式
        int resp_len = build_resp_command("RSET", node->key, (char*)node->value, resp_buf, buf_len);
        if (resp_len > 0) {
            fwrite(resp_buf, 1, resp_len, fp);
        }
    }
    // 递归中序遍历红黑树
    auto void rbtree_traverse_save(rbtree_node *node, FILE *fp, char *resp_buf, size_t buf_len) {
        if (node == global_rbtree.nil) return;
        rbtree_traverse_save(node->left, fp, resp_buf, buf_len);  // 左子树
        rbtree_save_node(node, fp, resp_buf, buf_len);            // 当前节点
        rbtree_traverse_save(node->right, fp, resp_buf, buf_len); // 右子树
    }

    // 开始遍历红黑树并保存
    rbtree_traverse_save(global_rbtree.root, snapshot_fp, resp_buf, sizeof(resp_buf));
   #endif
   #if ENABLE_HASH
   for (int i=0; i<global_hash.max_slots; i++){
      hashnode_t *node = global_hash.nodes[i];
      while (node){
         memset(resp_buf, 0, sizeof(resp_buf));
         int resp_len = build_resp_command("HSET", node->key, node->value, resp_buf, sizeof(resp_buf));
         fwrite(resp_buf, 1, resp_len, snapshot_fp);
         node = node->next;
      }
   }
   #endif
   #if ENABLE_SKIPTABLE
      skiptable_node_t *current = global_skiptable.header->forward[0];
       while (current) {
        memset(resp_buf, 0, sizeof(resp_buf));
        // 使用跳表对应的SSET命令构建RESP格式
        int resp_len = build_resp_command("SSET", current->key, current->value, resp_buf, sizeof(resp_buf));
        if (resp_len > 0) {
            fwrite(resp_buf, 1, resp_len, snapshot_fp);
        }
        current = current->forward[0];  // 移动到下一个节点
    }
   #endif

   fflush(snapshot_fp);//将用户态缓冲区数据刷到内核缓冲区；
   fsync(fileno(snapshot_fp));//强制内核将数据刷到磁盘（保证物理存储，避免断电丢失）；
   fclose(snapshot_fp);
   return 0;
}

//kvstore启动时，会自动调用它，把磁盘文件数据内容加载内存中(恢复)
//
int per_load_snapshot(void){
   FILE *snapshot_fp = fopen("snapshot_slave.txt", "rb");//以二进制读
   if (!snapshot_fp) return -1;
   char *data;
   char snapshot_resp[MAX_SINGLE_LINE] = {0};// char *野指针未初始化的 snapshot_resp 指向随机内存,返回的length会错误
   flag_load = true; 
	fseek(snapshot_fp, 0, SEEK_END);
	int length = ftell(snapshot_fp);
	data = (char *)malloc((length + 1) * sizeof(char));
	rewind(snapshot_fp);
	length = fread(data, 1, length, snapshot_fp);
	data[length] = '\0'; 
   fclose(snapshot_fp);
   int total_resp_len = kvs_protocol(data, length, snapshot_resp);
   free(data);
   //free(snapshot_resp); 
	return 0;

}


//journal

static FILE *journal_fp = NULL;
void journal_init(){
   journal_fp = fopen("journal_slave.txt","ab");//追加写以二进制
   if(!journal_fp){
      perror("journal_salve.txt");
      exit(1);
   }
}

// 修改后的 journal_append：存储+广播 RESP 格式命令
void journal_append(const char *op, const char *key, const char *value) {
    if (!key || key[0] == '\0') return;
    if (!journal_fp) journal_init();

    // 1. 构造 RESP 格式命令
    char resp_buf[MAX_SINGLE_LINE] = {0};  // 足够容纳 RESP 格式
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

int journal_replay(void){
   FILE *fp = fopen("journal_slave.txt", "rb");
   if(!fp){
      perror("journal_salve.txt");
      exit(1);
   }
   char *data;
   char *jour_resp; // 动态缓冲区指针
   flag_load = true; 
   fseek(fp, 0, SEEK_END);
   long file_len = ftell(fp); // 修正：用long接收文件长度
   fseek(fp, 0, SEEK_SET);

   data = (char *)malloc(file_len + 1);
   if (!data) {
      perror("malloc data failed");
      fclose(fp);
      exit(1);
   }
   size_t read_len = fread(data, 1, file_len, fp);
   data[read_len] = '\0';
   fclose(fp);

   // 步骤2：动态分配响应缓冲区（预估40万条响应，每条4字节，预留2倍空间）
   size_t resp_buf_size = 400000 * 4 * 2; // 3.2MB，可根据实际调整
   jour_resp = (char *)malloc(resp_buf_size);
   if (!jour_resp) {
      perror("malloc jour_resp failed");
      free(data);
      exit(1);
   }
   memset(jour_resp, 0, resp_buf_size);

   // 步骤3：解析命令（此时响应缓冲区足够大，不会溢出）
   int total_resp_len = kvs_protocol(data, read_len, jour_resp);

   // 步骤4：释放内存
   free(data);
   free(jour_resp); // 必须释放动态内存
   return 0;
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
   char escaped_result[MAX_SINGLE_LINE] = {0};
   switch(cmd){
#if ENABLE_ARRAY
    case KVS_CMD_SET:
         kv_ret = kvs_array_set(&global_array ,key, value);
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("SET", key, value);
         }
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
            ret=sprintf(response,"%s\r\n", escaped_result);
         }
         break;
    case KVS_CMD_DEL:
         kv_ret = kvs_array_del(&global_array ,key);
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("DEL", key, NULL);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("MOD", key, value);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("RSET", key, value);
         }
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
            ret=sprintf(response,"%s\r\n", escaped_result);
         }
         break;
    case KVS_CMD_RDEL:
         kv_ret = kvs_rbtree_del(&global_rbtree ,key);
         if (g_res_mode && !flag_load && !flag_article) {
               journal_append("RDEL", key, NULL);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("RMOD", key, value);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("HSET", key, value);
         }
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
            ret=sprintf(response,"%s\r\n", escaped_result);
         }
         break;
         }
    case KVS_CMD_HDEL:
         kv_ret = kvs_hash_del(&global_hash ,key);
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("HDEL", key, NULL);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("HMOD", key, value);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("SSET", key, value);
         }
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
            ret=sprintf(response,"%s\r\n", escaped_result);
         }
         break;
         }
    case KVS_CMD_SDEL:
         kv_ret = kvs_skiptable_del(&global_skiptable ,key);
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("SDEL", key,  NULL);
         }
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
         if (g_res_mode && !flag_load && !flag_article) {
            journal_append("SMOD", key, value);
         }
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
        return -2; // 长度解析失败
    }
    if (len < 0 || len >= max_buf_len) {
        return -3;  // 长度无效或超过缓冲区
    }

    // 读取内容（包含特殊字符）
    if (*p + len > end) {
        return -4;  // 内容长度不足
    }
    if (*p + len + 2 > end) {
        return 0;  // 不完整 ←←←← 关键修改！
    }
    memcpy(out_buf, *p, len);
    out_buf[len] = '\0';  // 加字符串结束符
    *p += len; 
    //printf("%d\n",len);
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
    if (*p >= end || (**p != '*' && **p != '+' && **p != '-')) {
        return -1;  // 不是数组，或已到末尾
    }
    if (**p == '-') {
        flag_multi = true;  //是批量
    }
    if (**p == '+') {
        flag_article = true;  //是文章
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
            return -4 - i;  
        }
    }
    return arr_len;  
}


int kvs_protocol(char *msg, int length, char *response) {

    if (!msg || !response || length <= 0 ) {
      if(flag_load) flag_load = !flag_load;
        return -1;
    }
    const char *p = msg;
    const char *msg_end = msg + length;
   //  printf("%zd\n", strlen(msg));
   //  printf("%s\n", msg_end-100);
    int total_written = 0;  
    
    // 为命令元素分配缓冲区（支持特殊字符）
    char cmd_elements[KVS_MAX_TOKENS][MAX_SINGLE_LINE];
    char *cmd_tokens[KVS_MAX_TOKENS];
    for (int i = 0; i < KVS_MAX_TOKENS; i++) {
        cmd_tokens[i] = cmd_elements[i];
        memset(cmd_elements[i], 0, MAX_SINGLE_LINE); 
    }

    // -------------------------- 循环解析多条RESP命令 --------------------------
    while (p < msg_end) {
        // 跳过命令间的空白字符（如多条命令间的空格、换行）
        p = resp_skip_whitespace(p, msg_end);
        if (p >= msg_end) break; // 已到消息末尾，退出循环

        // 解析单条RESP数组命令
        memset(cmd_elements, 0, sizeof(cmd_elements)); // 清空命令缓冲区
        int cmd_count = resp_parse_array(&p, msg_end, cmd_tokens, KVS_MAX_TOKENS, MAX_SINGLE_LINE);
        
        // 处理单条命令解析失败
        if (cmd_count <= 0) {
            //fprintf(stderr, "-ERROR: invalid RESP format (code: %d)\r\n", cmd_count);
            while (p < msg_end && (*p != '*' && *p != '+' && *p != '-')) p++;
            continue;
        }

        // -------------------------- 执行单条命令 --------------------------
      
         // 在解析并执行单条命令前添加
         char single_resp[MAX_SINGLE_LINE] = {0};
         kvs_protocol_filter(cmd_tokens, cmd_count, single_resp);
         // int written = sprintf(response + total_written, "%s", single_resp);
         // total_written += written;
            if (!flag_load) {
            if (flag_multi) {
               // 批量模式：追加
               size_t len = strlen(single_resp);
               memcpy(response + total_written, single_resp, len);
               response[total_written + len] = '\0';  // 确保结束
               total_written += len;
            } else {
               // 单条模式：直接覆盖 response 为当前响应
               size_t len = strlen(single_resp);
               memcpy(response, single_resp, len);
               response[len] = '\0';
               total_written = len;
               // 单条模式下，后续命令不应再处理（或继续处理粘包）
            }
         }
      }
        if(flag_load) flag_load = !flag_load;
        if(flag_article) flag_article = !flag_article;
        if(flag_multi) flag_multi = !flag_multi;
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
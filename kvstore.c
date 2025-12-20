#include "kvstore.h"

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
int g_res_mode = -1;  // 初始值-1表示未初始化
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
    // 1. 校验入参合法性
    if (msg == NULL || tokens == NULL) {
        return -1;
    }
    // 2. 去掉行尾的换行符(\n)和回车符(\r)，避免分割出带换行的token
    msg[strcspn(msg, "\n\r")] = '\0';
    // 3. 如果处理后是空字符串，直接返回0（空行）
    if (msg[0] == '\0') {
        return 0;
    }
    
    // 4. 找到命令和key的位置
    char *cmd_end = strchr(msg, ' ');
    if (cmd_end == NULL) {
        // 只有命令，没有参数
        tokens[0] = msg;
        return 1;
    }
    *cmd_end = '\0'; // 分割命令
    tokens[0] = msg;
    
    char *key_start = cmd_end + 1;
    char *key_end = strchr(key_start, ' ');
    if (key_end == NULL) {
        // 只有命令和key，没有value
        tokens[1] = key_start;
        return 2;
    }
    
    // 5. 对于SET命令，将key之后的所有内容作为value
    if (strcmp(tokens[0], "SET") == 0) {
        tokens[1] = key_start;
        *key_end = '\0'; // 分割key
        tokens[2] = key_end + 1;
        return 3;
    } else {
        // 其他命令最多取第三个token
        *key_end = '\0'; // 分割key
        tokens[1] = key_start;
        
        char *value_start = key_end + 1;
        char *value_end = strchr(value_start, ' ');
        if (value_end != NULL) {
            *value_end = '\0'; // 分割value
        }
        tokens[2] = value_start;
        return 3;
    }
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
   journal_fp = fopen("journal.txt","a+");
   if(!journal_fp){
      perror("journal.txt");
      exit(1);
   }
}

// Append operation to journal with proper escaping for special characters
void journal_append(const char *op,const char *key,const char *value){
   if(!journal_fp) journal_init();
   if(!key || key[0] == '\0') return ;
   if(value){
      fprintf(journal_fp, "%s %s %s\n", op, key, value);
   }else{
      fprintf(journal_fp,"%s %s\n", op, key);
   }

   // 强制刷新缓冲区到内核，确保数据不滞留内存
    fflush(journal_fp); 
    // 强制内核将数据刷到物理磁盘，防止断电丢失
    fsync(fileno(journal_fp));
}

int journal_replay(void){
   FILE *fp = fopen("journal.txt", "r");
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

      if(strcmp(op, "SET") == 0 && value){
        kvs_array_set(&global_array, key, value);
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
            ret=sprintf(response,"%s\r\n",result);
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
      if (!g_res_mode) kv_ret = per_save_snapshot();
      else kv_ret = 0;
         if(kv_ret == 0) {
            ret=sprintf(response,"SAVE OK\r\n");
         }else {
            ret=sprintf(response,"SAVE ERROR\r\n");
         }
         break;
         }
    case KVS_CMD_LOAD:{
      if (!g_res_mode)  kv_ret = per_load_snapshot();
      else  kv_ret = journal_replay();   //journal
         if(kv_ret == 0) {
            ret=sprintf(response,"LOAD OK\r\n");
         }else {
            ret=sprintf(response,"LOAD ERROR\r\n");
         }
         break;
         }
   default:
        ret=sprintf(response,"UNKNOWN COMMAND\r\n");
        break;
   }
   return ret;
}
   /**
 * SET K1 V1
 * GET K1
 * MOD K1 V2
 * EXIST K1
 * DEL K1
 * GET K1
 */
int kvs_protocol(char *msg, int length, char *response) {
    if (!msg || !response || length <= 0) {
        return -1;
    }

    const char *p = msg;
    const char *msg_end = msg + length; 

    char cmds[MAX_MULTI_CMDS][MAX_MULTI_LINE];
    int cmd_count = 0;

    while (p < msg_end && cmd_count < MAX_MULTI_CMDS) {
        int len = 0;

        while (p < msg_end && *p != '\n' && len < MAX_MULTI_LINE - 1) {
            if (*p != '\r') {
                cmds[cmd_count][len++] = *p;
            }
            p++;
        }

        // 跳过换行符\n（若存在）
        if (p < msg_end && *p == '\n') {
            p++;
        }

        // 清洗行尾空白（空格、制表符等）
        while (len > 0 && isspace((unsigned char)cmds[cmd_count][len - 1])) {
            len--;
        }

        // 给命令行加结束符
        cmds[cmd_count][len] = '\0';

        // 跳过空行
        if (len == 0) {
            continue;
        }

        // 命令数+1
        cmd_count++;
    }

    // 空批量检测（无有效命令）
    if (cmd_count == 0) {
        return snprintf(response, 512, "ERROR empty batch commands\r\n");
    }

    //  逐条执行命令
    char result_buf[8192] = {0};  // 批量结果缓冲区
    char single_resp[512] = {0};  // 单条命令响应缓冲区

    for (int i = 0; i < cmd_count; ++i) {
        char *sub_tokens[3] = {0};
        char line_copy[MAX_MULTI_LINE];
        
        // 拷贝命令行（防止分词函数修改原数组）
        strncpy(line_copy, cmds[i], sizeof(line_copy) - 1);
        line_copy[sizeof(line_copy) - 1] = '\0';  // 防止截断溢出

        // 分词（复用原有逻辑）
        int sub_count = kvs_split_tokens(line_copy, sub_tokens);
        if (sub_count <= 0) {
            snprintf(result_buf + strlen(result_buf),
                     sizeof(result_buf) - strlen(result_buf) - 1,
                     "[%d] ERROR: empty or invalid command\r\n", i + 1);
            continue;
        }

        // 执行单条命令（复用原有协议过滤逻辑）
        memset(single_resp, 0, sizeof(single_resp));
        kvs_protocol_filter(sub_tokens, sub_count, single_resp);
        // 追加单条结果到批量结果
        snprintf(result_buf + strlen(result_buf),
                 sizeof(result_buf) - strlen(result_buf) - 1,
                 "%s", single_resp);
    }

    // 将最终结果写入响应缓冲区
    return snprintf(response, 8192, "%s", result_buf);
}

/*
int kvs_protocol(char *msg,int length,char *response){
    //printf("recv %d :%s\n",length,msg);
//SET Key Value
//GET Key
//DEL key
    if(msg==NULL||length<=0||response==NULL) return -1;
    char *tokens[KVS_MAX_TOKENS]={0};
    int count = kvs_split_tokens(msg,tokens);
    if(count==-1) return -1;
    return kvs_protocol_filter(tokens,count,response);
}
*/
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



/*
*msg:request message
*length:length of request message
*response:need to send
*@return:length of response
*/
//port  kvs_protocol 和底层完全抽象隔离


void main(int argc, char *argv[]){
    if(argc !=3){
        printf("arg error\n");
    }
    int port = atoi(argv[1]); // 转成整数  
    //0->snapshot 1->journal
    g_res_mode = atoi(argv[2]); 
    init_kvengine();
      int ret = master_main();
      #if REACTOR_MAIN 
      reactor_main(port,kvs_protocol);
      #endif
      #if HOOK_MAIN 
      hook_main(port,kvs_protocol);
      #endif
      #if URING_MAIN 
      uring_main(port,kvs_protocol);
      #endif
    
}


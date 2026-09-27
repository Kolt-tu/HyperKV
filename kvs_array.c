#include "kvstore.h"
//singleton

int kvs_array_create(kvs_array_t *elm){
    if(!elm) return -1;
    if(elm->table) {
        printf("table has alloc\n");
        return -1;
    }
    elm->table=kvs_malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
    if (!elm->table) return -1;
    memset(elm->table, 0, KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));   // malloc 不保证清零
    // elm->table = pool_alloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
    // elm->table = malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
    elm->idx=0;
    elm->total=0;
    return 0;
}
int kvs_array_destroy(kvs_array_t *elm){
    if(!elm) return -1;
    if(elm->table) {
        // 原来只释放了 table，每个 key/value 字符串都泄漏了
        for (int i = 0; i < elm->total; i++) {
            kvs_free(elm->table[i].key);
            kvs_free(elm->table[i].value);
        }
        kvs_free(elm->table);
        elm->table = NULL;
    }
    elm->total = 0;
    elm->idx = 0;
    return 0;
}

int kvs_array_set(kvs_array_t *elm, char *key,char *value){
     if(elm == NULL ||key == NULL ||value == NULL) return -1;
     if(elm->total == KVS_ARRAY_SIZE) return -1;

     char *str = kvs_array_get(elm,key);
     if(str != NULL) return 1;

     char *kcopy = kvs_malloc(strlen(key) + 1);
     //char *kcopy = pool_alloc(strlen(key) + 1);
     //char *kcopy = malloc(strlen(key) + 1);
     if(kcopy == NULL) return -2;
     memset(kcopy, 0, strlen(key)+1);
     stpncpy(kcopy, key, strlen(key));

     char *kvalue = kvs_malloc(strlen(value) + 1);
     //char *kvalue = pool_alloc(strlen(value) + 1);
     //char *kvalue = malloc(strlen(value) + 1);
     if(kvalue == NULL) return -2;
     memset(kvalue, 0, strlen(value)+1);
     stpncpy(kvalue, value, strlen(value)); 

     int i=0;
     for (i = elm->idx;i < elm->total;i ++){
        if (elm->table[i].key == NULL){
            elm->table[i].key = kcopy;
            elm->table[i].value = kvalue;
            elm->total ++;

            return 0;
        }
     }

     if (i == elm->total && i < KVS_ARRAY_SIZE){
        elm -> table[i].key = kcopy;
        elm -> table[i].value = kvalue;
        elm -> total++;

     }
     return 0;
}

char* kvs_array_get(kvs_array_t *elm, char *key){

    if(elm == NULL ||key == NULL) return NULL;

    int i = 0;
    for (i = 0;i < elm->total;i ++){
        if (elm->table[i].key == NULL){
            continue;
        }
        if(strcmp(elm->table[i].key,key) == 0){
            return elm->table[i].value;
        }
    }
    return NULL;
}


/*
*@return<0,error=0,success,>0 no exist;
*/
int kvs_array_del(kvs_array_t *elm, char *key){
    if(elm == NULL ||key == NULL)  return -1;
    int i=0;
    for(i = 0;i < elm->total;i ++){
        if (strcmp(elm->table[i].key,key) == 0){
            kvs_free (elm->table[i].key);
            //pool_free(elm->table[i].key, strlen(elm->table[i].key) + 1);
            //free (elm->table[i].key);
            elm->table[i].key = NULL;

             kvs_free (elm->table[i].value);
            //pool_free(elm->table[i].value, strlen(elm->table[i].value) + 1);
             //free (elm->table[i].value);
            elm->table[i].value = NULL;
//error:total>1024            
            if(elm->total-1 == i) elm->total --;
            return 0;

        }
    }
    return i;
}
/*
*@return<0 error,=0 success,>0 no exist;
*/
int kvs_array_mod(kvs_array_t *elm, char *key,char *value){
    if(elm == NULL ||key == NULL ||value == NULL) return -1;

//error:>1024
    if (elm->total == 0){
        return KVS_ARRAY_SIZE;
    }
    int i=0;
    for(i = 0;i < elm->total;i ++){
        if (elm->table[i].key == NULL){
            continue;
        }
        if (strcmp(elm->table[i].key,key) == 0){
            kvs_free (elm->table[i].value);
            //pool_free(elm->table[i].value, strlen(elm->table[i].value) + 1);
            //free (elm->table[i].value);
            char *kvalue = pool_alloc(strlen(value) + 1);
            if(kvalue == NULL) return -2;
            memset(kvalue, 0, strlen(value)+1);
            stpncpy(kvalue, value, strlen(value));

            elm->table[i].value = kvalue;
            return 0;
        }
    }
    return i;
    
}

/*
*@return=0 success,>0 no exist;
*/
int kvs_array_exist(kvs_array_t *elm, char *key){
    if(elm == NULL ||key == NULL) return -1;
    char *str = kvs_array_get(elm,key);
     if(str != NULL) return 0;
     return 1;
}
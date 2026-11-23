


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kvstore.h"



rbtree_node *rbtree_mini(kvs_rbtree_t *T, rbtree_node *x) {
	while (x->left != T->nil) {
		x = x->left;
	}
	return x;
}

rbtree_node *rbtree_maxi(kvs_rbtree_t *T, rbtree_node *x) {
	while (x->right != T->nil) {
		x = x->right;
	}
	return x;
}

rbtree_node *rbtree_successor(kvs_rbtree_t *T, rbtree_node *x) {
	rbtree_node *y = x->parent;

	if (x->right != T->nil) {
		return rbtree_mini(T, x->right);
	}

	while ((y != T->nil) && (x == y->right)) {
		x = y;
		y = y->parent;
	}
	return y;
}


void rbtree_left_rotate(kvs_rbtree_t *T, rbtree_node *x) {

	rbtree_node *y = x->right;  // x  --> y  ,  y --> x,   right --> left,  left --> right

	x->right = y->left; //1 1
	if (y->left != T->nil) { //1 2
		y->left->parent = x;
	}

	y->parent = x->parent; //1 3
	if (x->parent == T->nil) { //1 4
		T->root = y;
	} else if (x == x->parent->left) {
		x->parent->left = y;
	} else {
		x->parent->right = y;
	}

	y->left = x; //1 5
	x->parent = y; //1 6
}


void rbtree_right_rotate(kvs_rbtree_t *T, rbtree_node *y) {

	rbtree_node *x = y->left;

	y->left = x->right;
	if (x->right != T->nil) {
		x->right->parent = y;
	}

	x->parent = y->parent;
	if (y->parent == T->nil) {
		T->root = x;
	} else if (y == y->parent->right) {
		y->parent->right = x;
	} else {
		y->parent->left = x;
	}

	x->right = y;
	y->parent = x;
}

void rbtree_insert_fixup(kvs_rbtree_t *T, rbtree_node *z) {

	while (z->parent->color == RED) { //z ---> RED
		if (z->parent == z->parent->parent->left) {
			rbtree_node *y = z->parent->parent->right;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
			} else {

				if (z == z->parent->right) {
					z = z->parent;
					rbtree_left_rotate(T, z);
				}

				z->parent->color = BLACK;
				z->parent->parent->color = RED;
				rbtree_right_rotate(T, z->parent->parent);
			}
		}else {
			rbtree_node *y = z->parent->parent->left;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
			} else {
				if (z == z->parent->left) {
					z = z->parent;
					rbtree_right_rotate(T, z);
				}

				z->parent->color = BLACK;
				z->parent->parent->color = RED;
				rbtree_left_rotate(T, z->parent->parent);
			}
		}
		
	}

	T->root->color = BLACK;
}


void rbtree_insert(kvs_rbtree_t *T, rbtree_node *z) {

	rbtree_node *y = T->nil;
	rbtree_node *x = T->root;

	while (x != T->nil) {
		y = x;
#if ENABLE_KEY_CHAR
   		if (strcmp(z->key , x->key) < 0) {
			x = x->left;
		} else if (strcmp(z->key , x->key) > 0) {
			x = x->right;
		} else { //Exist
			return ;
		}
#else
		if (z->key < x->key) {
			x = x->left;
		} else if (z->key > x->key) {
			x = x->right;
		} else { //Exist
			return ;
		}
#endif
	}

	z->parent = y;
	if (y == T->nil) {
		T->root = z;
#if ENABLE_KEY_CHAR
	} else if (strcmp(z->key , y->key) < 0) {
#else
	} else if (z->key < y->key) {
#endif
		y->left = z;
	} else {
		y->right = z;
	}

	z->left = T->nil;
	z->right = T->nil;
	z->color = RED;

	rbtree_insert_fixup(T, z);
}

void rbtree_delete_fixup(kvs_rbtree_t *T, rbtree_node *x) {

	while ((x != T->root) && (x->color == BLACK)) {
		if (x == x->parent->left) {

			rbtree_node *w= x->parent->right;
			if (w->color == RED) {
				w->color = BLACK;
				x->parent->color = RED;

				rbtree_left_rotate(T, x->parent);
				w = x->parent->right;
			}

			if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
				w->color = RED;
				x = x->parent;
			} else {

				if (w->right->color == BLACK) {
					w->left->color = BLACK;
					w->color = RED;
					rbtree_right_rotate(T, w);
					w = x->parent->right;
				}

				w->color = x->parent->color;
				x->parent->color = BLACK;
				w->right->color = BLACK;
				rbtree_left_rotate(T, x->parent);

				x = T->root;
			}

		} else {

			rbtree_node *w = x->parent->left;
			if (w->color == RED) {
				w->color = BLACK;
				x->parent->color = RED;
				rbtree_right_rotate(T, x->parent);
				w = x->parent->left;
			}

			if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
				w->color = RED;
				x = x->parent;
			} else {

				if (w->left->color == BLACK) {
					w->right->color = BLACK;
					w->color = RED;
					rbtree_left_rotate(T, w);
					w = x->parent->left;
				}

				w->color = x->parent->color;
				x->parent->color = BLACK;
				w->left->color = BLACK;
				rbtree_right_rotate(T, x->parent);

				x = T->root;
			}

		}
	}

	x->color = BLACK;
}

rbtree_node *rbtree_delete(kvs_rbtree_t *T, rbtree_node *z) {

	rbtree_node *y = T->nil;
	rbtree_node *x = T->nil;

	if ((z->left == T->nil) || (z->right == T->nil)) {
		y = z;
	} else {
		y = rbtree_successor(T, z);
	}

	if (y->left != T->nil) {
		x = y->left;
	} else if (y->right != T->nil) {
		x = y->right;
	}

	x->parent = y->parent;
	if (y->parent == T->nil) {
		T->root = x;
	} else if (y == y->parent->left) {
		y->parent->left = x;
	} else {
		y->parent->right = x;
	}

	if (y != z) {
#if ENABLE_KEY_CHAR
        
        void *tmp = z->key;
		z->key = y->key;
		y->key = tmp;

		tmp = z->value;
		z->value = y->value;
		y->value = tmp;
#else
		z->key = y->key;
		z->value = y->value;
#endif
	}

	if (y->color == BLACK) {
		rbtree_delete_fixup(T, x);
	}

	return y;
}

rbtree_node *rbtree_search(kvs_rbtree_t *T, KEY_TYPE key) {

	rbtree_node *node = T->root;
	while (node != T->nil) {
#if ENABLE_KEY_CHAR
        if (strcmp(key , node->key) < 0) {
			node = node->left;
		} else if (strcmp(key , node->key) > 0) {
			node = node->right;
		} else {
			return node;
		}

#else 
		if (key < node->key) {
			node = node->left;
		} else if (key > node->key) {
			node = node->right;
		} else {
			return node;
		}
#endif	
	}
	return T->nil;
}


void rbtree_traversal(kvs_rbtree_t *T, rbtree_node *node) {
	if (node != T->nil) {
		rbtree_traversal(T, node->left);
#if ENABLE_KEY_CHAR
		printf("key:%s, value:%s\n", node->key, (char *)node->value);
#else 
        printf("key:%d, color:%d\n", node->key, node->color);
#endif
		rbtree_traversal(T, node->right);
	}
}

int kvs_rbtree_create(kvs_rbtree_t *elm){
    
	if (elm == NULL) return -1;
	elm->nil = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
	if (elm->nil == NULL) return -1;
	memset(elm->nil, 0, sizeof(rbtree_node));   // malloc 不保证清零
	elm->nil->color = BLACK;
	elm->root = elm->nil;

	return 0;
}

// 后序遍历释放整棵树（先释放左右子树，再释放自己）
static void rbtree_free_subtree(kvs_rbtree_t *elm, rbtree_node *node) {
	if (node == elm->nil) return;
	rbtree_free_subtree(elm, node->left);
	rbtree_free_subtree(elm, node->right);
	kvs_free(node->key);
	kvs_free(node->value);
	kvs_free(node);
}

void kvs_rbtree_destroy(kvs_rbtree_t *elm){
    if (elm == NULL || elm->nil == NULL) return ;
	// 原来写的是 while (!(node = elm->root))：root 永远不为 NULL（指向 nil），
	// 所以循环一次都没执行，所有节点都泄漏了
	rbtree_free_subtree(elm, elm->root);
	kvs_free(elm->nil);
	elm->nil = NULL;
	elm->root = NULL;
}


int kvs_rbtree_set(kvs_rbtree_t *elm, char *key,char *value){

	if(elm == NULL ||key == NULL ||value == NULL) return -1;
    char *str = kvs_rbtree_get(elm,key);
    if(str != NULL) return 1;
	rbtree_node *node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
	if (node == NULL) return -2;

	size_t klen = strlen(key);
	node->key = kvs_malloc(klen + 1);
	if (node->key == NULL) {
		kvs_free(node);
		return -2;
	}
	memcpy(node->key, key, klen + 1);

	size_t vlen = strlen(value);
	node->value = kvs_malloc(vlen + 1);
	if (node->value == NULL) {
		kvs_free(node->key);
		kvs_free(node);
		return -2;
	}
	memcpy(node->value, value, vlen + 1);

	rbtree_insert(elm, node);

	return 0;
}

char* kvs_rbtree_get(kvs_rbtree_t *elm, char *key){
    if(elm == NULL ||key == NULL) return NULL;
	rbtree_node *node = rbtree_search(elm, key);
	if (!node || node == elm->nil) return NULL;
	return node->value;
}

int kvs_rbtree_del(kvs_rbtree_t *elm, char *key){
	if(elm == NULL ||key == NULL) return -1;
    rbtree_node *node = rbtree_search(elm, key);
    if (!node || node == elm->nil) return 1;
	rbtree_node *cur = rbtree_delete(elm, node);
	if (cur && cur != elm->nil) {
		kvs_free(cur->key);
		kvs_free(cur->value);
		kvs_free(cur);
	}

	return 0;
}

int kvs_rbtree_mod(kvs_rbtree_t *elm, char *key,char *value){
	if(elm == NULL ||key == NULL ||value == NULL) return -1;
	rbtree_node *node = rbtree_search(elm, key);
    if (!node || node == elm->nil) return 1;

	size_t vlen = strlen(value);
	char *nv = kvs_malloc(vlen + 1);
    if (!nv) return -2;
	memcpy(nv, value, vlen + 1);

	kvs_free(node->value);
	node->value = nv;

	return 0;
}

int kvs_rbtree_exist(kvs_rbtree_t *elm, char *key){
	if(elm == NULL ||key == NULL) return -1;
	rbtree_node *node = rbtree_search(elm, key);
    if (!node || node == elm->nil) return 1;
	return 0;
}


#if 0
int main() {

	char* keyArray[1] = {"king"};
	char* valueArray[1] = {"1king"};

	kvs_rbtree_t *T = (kvs_rbtree_t *)kvs_malloc(sizeof(kvs_rbtree_t));
	if (T == NULL) {
		printf("kvs_malloc failed\n");
		return -1;
	}
	
	T->nil = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
	T->nil->color = BLACK;
	T->root = T->nil;

	rbtree_node *node = T->nil;
	int i = 0;
	for (i = 0;i < 1;i ++) {
		node = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
        node->key = kvs_malloc(strlen(keyArray[i] + 1));
		memset(node->key, 0, strlen(keyArray[i] + 1));
        strcpy(node->key,keyArray[i]);

		node->value = kvs_malloc(strlen(valueArray[i] + 1));
		memset(node->value, 0, strlen(valueArray[i] + 1));
        strcpy(node->value,valueArray[i]);

		rbtree_insert(T, node);
		
	}

	rbtree_traversal(T, T->root);
	printf("----------------------------------------\n");

	for (i = 0;i < 1;i ++) {

		rbtree_node *node = rbtree_search(T, keyArray[i]);
		rbtree_node *cur = rbtree_delete(T, node);
		kvs_kvs_free(cur);

		rbtree_traversal(T, T->root);
		printf("----------------------------------------\n");
	}
	

	
}
#endif

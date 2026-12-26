#include "bitmap.h"
#include "hashmap.h"
#include "in_cksum.h"
#include "queue.h"
#include "rbtree.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct item {
    int key;
    struct rb_node node;
};

static struct item items[256];

static void test_bitmap(void)
{
    uint32_t map[3];
    unsigned int bit;
    unsigned int n;
    int last;

    for (bit = 0; bit < 3 * BITMAP_WORD_BITS; bit++) {
        memset(map, 0, sizeof(map));
        bitmap_set(map, bit);
        for (n = 0; n <= 3 * BITMAP_WORD_BITS; n++) {
            last = -1;
            if (n > bit)
                last = (int)bit;
            assert(bitmap_test(map, n, bit) == (n > bit));
            assert(!bitmap_test(map, n, bit + 1));
            assert(bitmap_last_bit(map, n) == last);
        }
    }
}

static void test_checksum(void)
{
    uint8_t data[259];
    unsigned int sum;
    unsigned int i;
    unsigned int off;
    uint16_t result;
    uint8_t bytes[sizeof(result)];

    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 73U);
    for (off = 0; off < 2; off++) {
        sum = 0;
        for (i = 0; i < sizeof(data) - off; i++) {
            result = in_checksum(data + off, i);
            memcpy(bytes, &result, sizeof(result));
            assert(((bytes[0] << 8) | bytes[1]) == (uint16_t)~sum);
            if (i & 1)
                sum += data[off + i];
            else
                sum += data[off + i] << 8;
            sum = (sum & 0xffffU) + (sum >> 16);
        }
    }
}

static void test_list(void)
{
    struct list_node head;
    struct list_node a;
    struct list_node b;

    list_node_init(&head);
    assert(list_empty(&head));
    list_add_prev(&head, &a);
    list_add_next(&head, &b);
    assert(head.next == &b && head.prev == &a);
    assert(b.next == &a && a.prev == &b);
    list_remove(&b);
    assert(head.next == &a && a.prev == &head);
    list_remove(&a);
    assert(head.next == &head && head.prev == &head);
}

static void test_queue(void)
{
    struct list_node head;
    struct list_node a;
    struct list_node b;

    list_node_init(&head);
    assert(!queue_dequeue(&head));
    queue_enqueue(&head, &a);
    queue_enqueue(&head, &b);
    assert(queue_dequeue(&head) == &a);
    queue_enqueue(&head, &a);
    assert(queue_dequeue(&head) == &b);
    assert(queue_dequeue(&head) == &a);
    assert(!queue_dequeue(&head));
}

static void check_keys(int type, void *a, void *b, void *alias)
{
    struct hashmap map;

    hashmap_init(&map, 1, type);
    assert(!hashmap_get(&map, a));
    hashmap_put(&map, a, a);
    hashmap_put(&map, b, b);
    assert(hashmap_contains(&map, alias));
    assert(hashmap_get(&map, alias) == a);
    hashmap_put(&map, alias, b);
    assert(hashmap_get(&map, a) == b);
    assert(hashmap_remove(&map, alias));
    assert(!hashmap_contains(&map, a));
    assert(!hashmap_remove(&map, a));
    assert(hashmap_get(&map, b) == b);
    assert(hashmap_remove(&map, b));
    hashmap_put(&map, a, a);
    hashmap_put(&map, b, b);
    hashmap_clear(&map);
    assert(!hashmap_contains(&map, a));
    assert(!hashmap_contains(&map, b));
    hashmap_put(&map, b, b);
    hashmap_destroy(&map);
    assert(!map.buckets && map.bucket_count == 0);
    hashmap_clear(&map);
    hashmap_destroy(&map);
}

static void test_hashmap(void)
{
    char a[] = "sscp";
    char b[] = "sscp";
    char c[] = "scp";

    check_keys(HASHMAP_KEY_STRING, a, c, b);
    check_keys(HASHMAP_KEY_PTR, a, b, a);
    check_keys(HASHMAP_KEY_INT, (void *)1, (void *)2, (void *)1);
}

static int compare(struct rb_node *a, struct rb_node *b)
{
    return container_of(a, struct item, node)->key - container_of(b, struct item, node)->key;
}

static int black_height(struct rb_node *node, struct rb_node *parent)
{
    int left;
    int right;

    if (!node)
        return 0;
    assert(node->rb_parent == parent);
    left = black_height(node->rb_left, node);
    right = black_height(node->rb_right, node);
    assert(left == right);
    if (node->rb_color == RB_BLACK)
        return left + 1;
    assert(parent && parent->rb_color == RB_BLACK);
    return left;
}

static void check_tree(struct rb_root *root, unsigned int count)
{
    struct rb_node *node;
    struct rb_node *prev = NULL;

    assert(root->count == count);
    assert(root->first_node == rb_first(root));
    assert(root->last_node == rb_last(root));
    black_height(root->rb_node, NULL);
    for (node = rb_first(root); node; node = rb_next(node)) {
        assert(count > 0);
        assert(rb_prev(node) == prev);
        if (prev)
            assert(compare(prev, node) < 0);
        prev = node;
        count--;
    }
    assert(!count && prev == root->last_node);
}

static void test_rbtree(void)
{
    struct rb_root root;
    struct rb_node *node;
    unsigned int i;

    rb_root_init(&root, compare);
    check_tree(&root, 0);
    for (i = 0; i < 256; i++) {
        items[i].key = (i * 73U) & 255U;
        rb_node_init(&items[i].node);
        rb_insert_node(&root, &items[i].node);
        check_tree(&root, i + 1);
    }
    for (i = 0; i < 256; i++) {
        node = &items[(i * 37U) & 255U].node;
        assert(search_node(&root, node) == node);
        assert(rb_first_greater(&root, node) == rb_next(node));
        rb_remove_node(&root, node);
        assert(!search_node(&root, node));
        check_tree(&root, 255 - i);
    }
}

static int test_replace(void)
{
    struct rb_root root;
    struct item original[3] = { {.key = 1}, {.key = 0}, {.key = 2} };
    struct item replacements[3];
    unsigned int i;

    rb_root_init(&root, compare);
    for (i = 0; i < 3; i++)
        rb_insert_node(&root, &original[i].node);
    for (i = 0; i < 3; i++) {
        replacements[i].key = original[i].key;
        rb_replace_node(&original[i].node, &replacements[i].node, &root);
        assert(search_node(&root, &original[i].node) == &replacements[i].node);
    }
    if (root.first_node != rb_first(&root) || root.last_node != rb_last(&root)) {
        fprintf(stderr, "rb_replace_node: stale first=%d last=%d\n",
                root.first_node != rb_first(&root), root.last_node != rb_last(&root));
        return 1;
    }
    check_tree(&root, 3);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    if (!strcmp(argv[1], "bitmap"))
        test_bitmap();
    else if (!strcmp(argv[1], "in_cksum"))
        test_checksum();
    else if (!strcmp(argv[1], "link_list"))
        test_list();
    else if (!strcmp(argv[1], "queue"))
        test_queue();
    else if (!strcmp(argv[1], "hashmap"))
        test_hashmap();
    else if (!strcmp(argv[1], "rbtree")) {
        test_rbtree();
        return test_replace();
    } else
        return 2;
    return 0;
}

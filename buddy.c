#include "buddy.h"

#define NULL ((void *)0)

#define PAGE_SIZE 4096
#define MAX_RANK 16
#define MAX_PAGES (1 << (MAX_RANK - 1)) /* 2^15 = 32768 */

/* Per-page metadata. Index is page index (offset / PAGE_SIZE). */
typedef struct page_meta {
    int free;        /* 1 if free, 0 if allocated */
    int rank;        /* rank of the block starting at this page (if free, block rank; if allocated, allocated rank); valid only for block-head pages */
    int is_head;     /* 1 if this page is the head of a block in the buddy tree */
    int next;        /* next free block head index (-1 if none) */
    int prev;        /* prev free block head index (-1 if none) */
} page_meta_t;

static page_meta_t g_meta[MAX_PAGES];
static int g_free_list[MAX_RANK + 2]; /* free_list[r] = head index of free list for rank r, 1-indexed */
static unsigned char *g_base = NULL;
static int g_npages = 0;

static inline int page_index(void *p) {
    unsigned long off = (unsigned long)((unsigned char *)p - g_base);
    return (int)(off / PAGE_SIZE);
}

static inline void *page_addr(int idx) {
    return (void *)(g_base + (unsigned long)idx * PAGE_SIZE);
}

static inline int valid_page_addr(void *p) {
    if (g_base == NULL) return 0;
    if ((unsigned char *)p < g_base) return 0;
    unsigned long off = (unsigned long)((unsigned char *)p - g_base);
    if (off % PAGE_SIZE != 0) return 0;
    int idx = (int)(off / PAGE_SIZE);
    if (idx < 0 || idx >= g_npages) return 0;
    return 1;
}

static void list_remove(int rank, int idx) {
    int prev = g_meta[idx].prev;
    int next = g_meta[idx].next;
    if (prev != -1) g_meta[prev].next = next;
    else g_free_list[rank] = next;
    if (next != -1) g_meta[next].prev = prev;
    g_meta[idx].prev = -1;
    g_meta[idx].next = -1;
}

static void list_insert(int rank, int idx) {
    int head = g_free_list[rank];
    g_meta[idx].prev = -1;
    g_meta[idx].next = head;
    if (head != -1) g_meta[head].prev = idx;
    g_free_list[rank] = idx;
}

int init_page(void *p, int pgcount) {
    if (p == NULL || pgcount <= 0) return -EINVAL;
    g_base = (unsigned char *)p;
    g_npages = pgcount;

    for (int i = 0; i < MAX_PAGES; i++) {
        g_meta[i].free = 0;
        g_meta[i].rank = 0;
        g_meta[i].is_head = 0;
        g_meta[i].next = -1;
        g_meta[i].prev = -1;
    }
    for (int r = 0; r <= MAX_RANK + 1; r++) g_free_list[r] = -1;

    /* Split pgcount into power-of-2 blocks starting from lowest address.
       Use the largest block possible at each step up to MAX_RANK. */
    int idx = 0;
    int remaining = pgcount;
    while (remaining > 0) {
        /* Find the largest rank r such that 2^(r-1) <= remaining and idx is aligned to 2^(r-1) */
        int best_r = 1;
        for (int r = MAX_RANK; r >= 1; r--) {
            int sz = 1 << (r - 1);
            if (sz <= remaining && (idx % sz) == 0) {
                best_r = r;
                break;
            }
        }
        int sz = 1 << (best_r - 1);
        g_meta[idx].free = 1;
        g_meta[idx].rank = best_r;
        g_meta[idx].is_head = 1;
        list_insert(best_r, idx);
        idx += sz;
        remaining -= sz;
    }
    return OK;
}

void *alloc_pages(int rank) {
    if (rank < 1 || rank > MAX_RANK) return ERR_PTR(-EINVAL);
    if (g_base == NULL) return ERR_PTR(-ENOSPC);

    /* Find smallest rank r >= rank with non-empty free list */
    int r;
    for (r = rank; r <= MAX_RANK; r++) {
        if (g_free_list[r] != -1) break;
    }
    if (r > MAX_RANK) return ERR_PTR(-ENOSPC);

    /* To maintain lowest-address-first allocation, pick the lowest-index free block */
    int best = g_free_list[r];
    for (int cur = g_meta[best].next; cur != -1; cur = g_meta[cur].next) {
        if (cur < best) best = cur;
    }
    int idx = best;
    list_remove(r, idx);

    /* Split down to target rank */
    while (r > rank) {
        r--;
        int buddy_idx = idx + (1 << (r - 1));
        /* Buddy becomes free at rank r */
        g_meta[buddy_idx].free = 1;
        g_meta[buddy_idx].rank = r;
        g_meta[buddy_idx].is_head = 1;
        list_insert(r, buddy_idx);
        /* idx stays as head of smaller block */
        g_meta[idx].rank = r;
        g_meta[idx].is_head = 1;
    }

    g_meta[idx].free = 0;
    g_meta[idx].rank = rank;
    g_meta[idx].is_head = 1;
    g_meta[idx].next = -1;
    g_meta[idx].prev = -1;
    return page_addr(idx);
}

int return_pages(void *p) {
    if (!valid_page_addr(p)) return -EINVAL;
    int idx = page_index(p);
    if (!g_meta[idx].is_head) return -EINVAL;
    if (g_meta[idx].free) return -EINVAL;

    int r = g_meta[idx].rank;
    if (r < 1 || r > MAX_RANK) return -EINVAL;

    g_meta[idx].free = 1;

    /* Merge with buddy while possible */
    while (r < MAX_RANK) {
        int block_size = 1 << (r - 1);
        int buddy_idx = idx ^ block_size;
        /* Buddy must be within range and a free block of same rank */
        if (buddy_idx + block_size > g_npages) break;
        if (!g_meta[buddy_idx].is_head) break;
        if (!g_meta[buddy_idx].free) break;
        if (g_meta[buddy_idx].rank != r) break;

        /* Remove buddy from free list */
        list_remove(r, buddy_idx);

        /* The merged block's head is the lower of the two */
        int merged = (idx < buddy_idx) ? idx : buddy_idx;
        int other = (idx < buddy_idx) ? buddy_idx : idx;
        g_meta[other].is_head = 0;
        g_meta[other].free = 0;
        g_meta[other].rank = 0;

        idx = merged;
        r++;
        g_meta[idx].rank = r;
        g_meta[idx].is_head = 1;
        g_meta[idx].free = 1;
    }

    list_insert(r, idx);
    return OK;
}

int query_ranks(void *p) {
    if (!valid_page_addr(p)) return -EINVAL;
    int idx = page_index(p);

    /* If the page is the head of an allocated block, return its rank */
    if (g_meta[idx].is_head && !g_meta[idx].free) {
        return g_meta[idx].rank;
    }

    /* Otherwise find the free block head that covers this page.
       Walk through free lists from largest to smallest looking for a block that covers idx. */
    for (int r = MAX_RANK; r >= 1; r--) {
        int sz = 1 << (r - 1);
        for (int cur = g_free_list[r]; cur != -1; cur = g_meta[cur].next) {
            if (idx >= cur && idx < cur + sz) {
                return r;
            }
        }
    }

    /* Could be part of an allocated larger block (interior page) - scan downward */
    /* Find the nearest head at or before idx */
    for (int i = idx; i >= 0; i--) {
        if (g_meta[i].is_head) {
            int sz = 1 << (g_meta[i].rank - 1);
            if (i + sz > idx) {
                return g_meta[i].rank;
            }
            break;
        }
    }
    return -EINVAL;
}

int query_page_counts(int rank) {
    if (rank < 1 || rank > MAX_RANK) return -EINVAL;
    int count = 0;
    for (int cur = g_free_list[rank]; cur != -1; cur = g_meta[cur].next) count++;
    return count;
}

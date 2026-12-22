/**
 * Author: luoqi
 * Description: Comprehensive test suite for the QMem allocator.
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "qmem.h"

#define COLOR_GREEN "\x1b[32m"
#define COLOR_RED   "\x1b[31m"
#define COLOR_RESET "\x1b[0m"

static int g_checks = 0;
static int g_failed = 0;
static int g_tests = 0;
static int g_tests_failed = 0;

static void test_check(int cond, const char *msg, int line)
{
    g_checks++;
    if(!cond) {
        g_failed++;
        printf(COLOR_RED "    FAIL(line %d): %s" COLOR_RESET "\n", line, msg);
    }
}

#define CHECK(cond, msg) test_check((cond) != 0, (msg), __LINE__)

#define RUN_TEST(fn) \
    do { \
        int failed_before = g_failed; \
        printf("[ RUN  ] %s\n", #fn); \
        fn(); \
        g_tests++; \
        if(g_failed == failed_before) { \
            printf(COLOR_GREEN "[  OK  ] %s" COLOR_RESET "\n", #fn); \
        } else { \
            g_tests_failed++; \
            printf(COLOR_RED "[ FAIL ] %s" COLOR_RESET "\n", #fn); \
        } \
    } while(0)

/* ---------- Common helpers ---------- */

static size_t align_up_size(size_t size, size_t align)
{
    return (size + align - 1) & ~(align - 1);
}

static size_t hdr_size(const QMem *mem)
{
    return align_up_size(sizeof(QMemBlock), mem->align);
}

static size_t pool_bytes(const QMem *mem)
{
    return (size_t)((uint8_t *)mem->pool_end - (uint8_t *)mem->pool_start);
}

static size_t min_required_align(void)
{
    size_t a = sizeof(void *);
    if(_Alignof(QMemBlock) > a) {
        a = _Alignof(QMemBlock);
    }
    return a;
}

/* Validate the whole block chain and accounting invariants.
   check_max: max_block is only guaranteed up-to-date after init/status/defrag. */
static int validate_pool(QMem *mem, int check_max)
{
    if(!mem || !mem->blocks) {
        printf("    validate: missing mem/blocks\n");
        return 0;
    }
    uintptr_t start = (uintptr_t)mem->pool_start;
    uintptr_t end = (uintptr_t)mem->pool_end;
    if(end <= start) {
        printf("    validate: invalid pool range\n");
        return 0;
    }
    if(mem->align == 0 || (mem->align & (mem->align - 1)) != 0) {
        printf("    validate: invalid align\n");
        return 0;
    }
    if((uintptr_t)mem->blocks != start) {
        printf("    validate: blocks does not start at pool_start\n");
        return 0;
    }
    size_t hdr = hdr_size(mem);
    size_t sum = 0;
    size_t free_sum = 0;
    size_t largest_free = 0;
    QMemBlock *prev = NULL;

    for(QMemBlock *b = mem->blocks; b != NULL; b = b->next) {
        uintptr_t addr = (uintptr_t)b;
        if(addr < start || addr >= end || (size_t)(end - addr) < hdr) {
            printf("    validate: block address out of range\n");
            return 0;
        }
        if((addr & (mem->align - 1)) != 0) {
            printf("    validate: misaligned block header\n");
            return 0;
        }
        if(b->prev != prev) {
            printf("    validate: broken prev link\n");
            return 0;
        }
        if(b->magic != mem->magic) {
            printf("    validate: wrong block magic\n");
            return 0;
        }
        if(b->used != 0 && b->used != 1) {
            printf("    validate: invalid used flag\n");
            return 0;
        }
        if(b->size < hdr || b->size > (size_t)(end - addr)) {
            printf("    validate: invalid block size\n");
            return 0;
        }
        if((b->size & (mem->align - 1)) != 0) {
            printf("    validate: block size not aligned\n");
            return 0;
        }
        if(((addr + hdr) & (mem->align - 1)) != 0) {
            printf("    validate: payload not aligned\n");
            return 0;
        }
        if(prev != NULL) {
            if((uintptr_t)prev + prev->size != addr) {
                printf("    validate: blocks not physically contiguous\n");
                return 0;
            }
            if(!prev->used && !b->used) {
                printf("    validate: adjacent free blocks not merged\n");
                return 0;
            }
        }
        sum += b->size;
        if(!b->used) {
            free_sum += b->size;
            if(b->size > largest_free) {
                largest_free = b->size;
            }
        }
        prev = b;
    }
    if(prev == NULL || (uintptr_t)prev + prev->size != end) {
        printf("    validate: last block does not end at pool_end\n");
        return 0;
    }
    if(sum != (size_t)(end - start)) {
        printf("    validate: block sizes sum mismatch (%zu != %zu)\n",
               sum, (size_t)(end - start));
        return 0;
    }
    if(mem->total_free != free_sum) {
        printf("    validate: total_free mismatch (%zu != %zu)\n",
               mem->total_free, free_sum);
        return 0;
    }
    if(check_max && mem->max_block != largest_free) {
        printf("    validate: max_block mismatch (%zu != %zu)\n",
               mem->max_block, largest_free);
        return 0;
    }
    return 1;
}

static void fill_pattern(uint8_t *ptr, size_t size, uint8_t tag)
{
    for(size_t i = 0; i < size; i++) {
        ptr[i] = (uint8_t)(tag + (uint8_t)(i * 31u) + (uint8_t)(i >> 3));
    }
}

static int check_pattern(const uint8_t *ptr, size_t size, uint8_t tag)
{
    for(size_t i = 0; i < size; i++) {
        uint8_t expect = (uint8_t)(tag + (uint8_t)(i * 31u) + (uint8_t)(i >> 3));
        if(ptr[i] != expect) {
            return 0;
        }
    }
    return 1;
}

/* ---------- Lock callback tracking ---------- */

static int g_lock_events = 0;
static int g_lock_depth = 0;
static int g_lock_violation = 0;

static void test_lock_cb(bool lock)
{
    g_lock_events++;
    if(lock) {
        if(g_lock_depth != 0) {
            g_lock_violation = 1;
        }
        g_lock_depth++;
    } else {
        if(g_lock_depth != 1) {
            g_lock_violation = 1;
        }
        g_lock_depth--;
    }
}

static void reset_lock_stats(void)
{
    g_lock_events = 0;
    g_lock_depth = 0;
    g_lock_violation = 0;
}

/* ---------- Initialization tests ---------- */

static void test_init_valid(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    memset(pool, 0, sizeof(pool));

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init should succeed");
    CHECK(mem.blocks == (QMemBlock *)mem.pool_start,
          "blocks should start at pool_start");
    CHECK(mem.pool_start != NULL && mem.pool_end != NULL,
          "pool range should be set");
    CHECK(mem.align == 8, "align should be stored");
    size_t hdr = align_up_size(sizeof(QMemBlock), 8);
    size_t expected_min_split = hdr > 16 ? hdr : 16;
    CHECK(mem.min_split == expected_min_split,
          "min_split should be stored (clamped to header size)");
    CHECK(mem.magic == 0x55, "magic should be stored");
    CHECK(mem.lock == NULL, "lock should be NULL");
    CHECK(mem.total_free == pool_bytes(&mem),
          "initial total_free should equal usable pool size");
    CHECK(mem.max_block == pool_bytes(&mem),
          "initial max_block should equal usable pool size");
    CHECK(mem.total_free <= sizeof(pool), "free size must fit in pool");
    CHECK(validate_pool(&mem, 1), "pool invariants after init");
}

static void test_init_invalid(void)
{
    static _Alignas(64) uint8_t pool[512];
    QMem mem;
    memset(&mem, 0xAA, sizeof(mem));

    CHECK(qmem_init(NULL, pool, sizeof(pool), 8, 16, 0x55, NULL) != 0,
          "init with NULL mem should fail");
    CHECK(qmem_init(&mem, NULL, sizeof(pool), 8, 16, 0x55, NULL) != 0,
          "init with NULL mempool should fail");
    CHECK(mem.blocks == NULL, "failed init should clear mem state");

    memset(&mem, 0xAA, sizeof(mem));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 0, 16, 0x55, NULL) != 0,
          "init with align 0 should fail");
    CHECK(mem.blocks == NULL, "failed init should clear mem state");

    CHECK(qmem_init(&mem, pool, sizeof(pool), 3, 16, 0x55, NULL) != 0,
          "init with non-power-of-two align should fail");
    CHECK(qmem_init(&mem, pool, sizeof(pool), 6, 16, 0x55, NULL) != 0,
          "init with non-power-of-two align 6 should fail");
    CHECK(qmem_init(&mem, pool, sizeof(pool), 12, 16, 0x55, NULL) != 0,
          "init with non-power-of-two align 12 should fail");

    size_t hdr = align_up_size(sizeof(QMemBlock), 8);
    CHECK(qmem_init(&mem, pool, 0, 8, 16, 0x55, NULL) != 0,
          "init with zero size should fail");
    CHECK(qmem_init(&mem, pool, hdr - 1, 8, 16, 0x55, NULL) != 0,
          "init with a pool smaller than the header should fail");
    CHECK(qmem_init(&mem, pool, SIZE_MAX, 8, 16, 0x55, NULL) != 0,
          "init with overflowing size should fail");
    CHECK(mem.blocks == NULL, "failed init should leave mem unusable");

    /* Unaligned pool pointer where adjustment exceeds provided size */
    CHECK(qmem_init(&mem, pool + 7, 0, 8, 16, 0x55, NULL) != 0,
          "init with unaligned pointer and zero size should fail");
}

static void test_init_alignment_and_clamping(void)
{
    static _Alignas(64) uint8_t pool[2048];

    /* Align smaller than pointer/header alignment is promoted */
    QMem mem;
    size_t min_align = min_required_align();
    CHECK(qmem_init(&mem, pool, sizeof(pool), 1, 4, 0x33, NULL) == 0,
          "init with align 1 should be promoted and succeed");
    CHECK(mem.align == min_align,
          "align should be promoted to minimum required alignment");
    CHECK(mem.min_split == hdr_size(&mem),
          "min_split below header size should be clamped to header size");
    CHECK(validate_pool(&mem, 1), "invariants after clamping");
    void *p = qmem_alloc(&mem, 16);
    CHECK(p != NULL && ((uintptr_t)p % min_align) == 0,
          "payload should respect promoted alignment");
    qmem_free(&mem, p);

    /* Unaligned pool start and alignment rounding of usable size */
    CHECK(qmem_init(&mem, pool + 1, sizeof(pool) - 1, 16, 32, 0x44, NULL) == 0,
          "init with unaligned pool should succeed");
    CHECK(((uintptr_t)mem.pool_start % 16) == 0,
          "pool_start should be aligned up");
    CHECK((pool_bytes(&mem) % 16) == 0,
          "usable pool size should be rounded down to align");
    CHECK(mem.min_split == 32, "min_split bigger than header keeps requested value");
    CHECK(validate_pool(&mem, 1), "invariants after unaligned init");

    /* min_split larger than pool is clamped to pool size */
    static _Alignas(64) uint8_t small[128];
    CHECK(qmem_init(&mem, small, sizeof(small), 8, 10000, 0x55, NULL) == 0,
          "init with huge min_split should succeed");
    CHECK(mem.min_split == pool_bytes(&mem),
          "min_split larger than pool should be clamped to pool size");
    CHECK(validate_pool(&mem, 1), "invariants after min_split clamp");

    /* Exact header sized pool */
    size_t hdr = align_up_size(sizeof(QMemBlock), 8);
    CHECK(qmem_init(&mem, small, hdr, 8, 16, 0x55, NULL) == 0,
          "init with exact header sized pool should succeed");
    CHECK(mem.total_free == hdr && mem.max_block == hdr,
          "exact header sized pool stats");
    CHECK(qmem_alloc(&mem, 1) == NULL,
          "cannot allocate payload in header only pool");
    CHECK(qmem_status(&mem) == 0, "status on header only pool");
    CHECK(validate_pool(&mem, 1), "invariants header only pool");

    /* Re-initializing clears previous state */
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x77, NULL) == 0,
          "re-init should succeed");
    void *keep = qmem_alloc(&mem, 64);
    CHECK(keep != NULL, "alloc before re-init");
    CHECK(qmem_init(&mem, pool, sizeof(pool), 16, 32, 0x88, test_lock_cb) == 0,
          "second re-init should succeed");
    CHECK(mem.magic == 0x88 && mem.align == 16,
          "re-init should replace configuration");
    CHECK(validate_pool(&mem, 1), "invariants after re-init");
}

/* ---------- Alignment tests ---------- */

static void test_alignment_all(void)
{
    static const size_t aligns[] = { 4, 8, 16, 32, 64, 128 };
    static _Alignas(128) uint8_t pool[8192];

    for(size_t i = 0; i < sizeof(aligns) / sizeof(aligns[0]); i++) {
        size_t align = aligns[i];
        QMem mem;
        memset(pool, 0, sizeof(pool));
        CHECK(qmem_init(&mem, pool + 3, sizeof(pool) - 3, align, 32, 0x5A, NULL) == 0,
              "init should support arbitrary power-of-two alignment");
        CHECK((uintptr_t)mem.pool_start % align == 0,
              "pool_start should be aligned");

        void *ptrs[6];
        size_t sizes[6] = { 1, 7, 16, 33, 100, 127 };
        for(size_t k = 0; k < 6; k++) {
            ptrs[k] = qmem_alloc(&mem, sizes[k]);
            CHECK(ptrs[k] != NULL, "allocation should succeed");
            if(ptrs[k]) {
                CHECK(((uintptr_t)ptrs[k] % align) == 0,
                      "payload must satisfy requested alignment");
                CHECK((uint8_t *)ptrs[k] >= (uint8_t *)mem.pool_start &&
                      (uint8_t *)ptrs[k] + sizes[k] <= (uint8_t *)mem.pool_end,
                      "payload must stay inside pool");
                fill_pattern((uint8_t *)ptrs[k], sizes[k],
                             (uint8_t)(i * 10 + k));
            }
        }
        CHECK(validate_pool(&mem, 0), "pool invariants for large alignment");

        for(size_t k = 0; k < 6; k++) {
            if(ptrs[k]) {
                CHECK(check_pattern((uint8_t *)ptrs[k], sizes[k],
                                    (uint8_t)(i * 10 + k)),
                      "payload data must not overlap");
                CHECK(qmem_free(&mem, ptrs[k]) == 0,
                      "free should succeed");
            }
        }
        CHECK(qmem_status(&mem) == 0, "status should succeed");
        CHECK(mem.total_free == pool_bytes(&mem) &&
              mem.max_block == pool_bytes(&mem),
              "all memory should be reclaimed");
        CHECK(validate_pool(&mem, 1), "invariants after freeing aligned blocks");
    }
}

/* ---------- Allocation tests ---------- */

static void test_alloc_basic_and_limits(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    memset(pool, 0, sizeof(pool));

    /* Uninitialized QMem must be rejected */
    QMem zero = { 0 };
    CHECK(qmem_alloc(&zero, 16) == NULL, "alloc on zero mem should fail");
    CHECK(qmem_free(&zero, pool) != 0, "free on zero mem should fail");
    CHECK(qmem_realloc(&zero, NULL, 16) == NULL,
          "realloc on zero mem should fail");
    CHECK(qmem_status(&zero) != 0, "status on zero mem should fail");
    CHECK(qmem_defrag(&zero) != 0, "defrag on zero mem should fail");

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init should succeed");
    CHECK(qmem_alloc(NULL, 16) == NULL, "alloc with NULL mem should fail");
    CHECK(qmem_alloc(&mem, 0) == NULL, "alloc with zero size should fail");

    void *a = qmem_alloc(&mem, 100);
    void *b = qmem_alloc(&mem, 200);
    CHECK(a != NULL && b != NULL, "basic allocations should succeed");
    CHECK(a != b, "allocations should have distinct addresses");
    CHECK(validate_pool(&mem, 0), "invariants after basic allocations");
    fill_pattern((uint8_t *)a, 100, 1);
    fill_pattern((uint8_t *)b, 200, 2);

    /* Out of memory request must fail without modifying state */
    size_t free_before = mem.total_free;
    void *too_big = qmem_alloc(&mem, 1000);
    CHECK(too_big == NULL, "oversized allocation should fail");
    CHECK(mem.total_free == free_before,
          "failed allocation must not change total_free");
    CHECK(check_pattern((uint8_t *)a, 100, 1) &&
          check_pattern((uint8_t *)b, 200, 2),
          "failed allocation must not corrupt live blocks");
    CHECK(validate_pool(&mem, 0), "invariants after failed allocation");

    /* Overflowing requests */
    CHECK(qmem_alloc(&mem, SIZE_MAX) == NULL,
          "SIZE_MAX allocation should fail");
    CHECK(qmem_alloc(&mem, SIZE_MAX - 1) == NULL,
          "SIZE_MAX-1 allocation should fail");
    CHECK(qmem_alloc(&mem, SIZE_MAX - sizeof(QMemBlock)) == NULL,
          "overflowing header+size should fail");
    CHECK(mem.total_free == free_before,
          "overflow requests must not change total_free");
    CHECK(validate_pool(&mem, 0), "invariants after overflow requests");

    /* First-fit reuse */
    CHECK(qmem_free(&mem, a) == 0, "free first block");
    void *a2 = qmem_alloc(&mem, 100);
    CHECK(a2 == a, "first-fit should reuse freed block");
    CHECK(qmem_free(&mem, a2) == 0, "free reused block");

    /* Free everything and allocate the full pool */
    CHECK(qmem_free(&mem, b) == 0, "free second block");
    CHECK(qmem_status(&mem) == 0, "status after free all");
    CHECK(mem.total_free == pool_bytes(&mem) &&
          mem.max_block == pool_bytes(&mem),
          "all memory should be free again");
    CHECK(validate_pool(&mem, 1), "invariants after free all");

    size_t hdr = hdr_size(&mem);
    size_t usable = pool_bytes(&mem);
    size_t full_req = usable - hdr;
    void *full = qmem_alloc(&mem, full_req);
    CHECK(full != NULL, "allocation of whole usable pool should succeed");
    CHECK(mem.total_free == 0, "whole pool allocation leaves zero free");
    CHECK(qmem_alloc(&mem, 1) == NULL,
          "no allocation should fit after full pool allocation");
    CHECK(qmem_free(&mem, full) == 0, "free full pool allocation");
    CHECK(qmem_status(&mem) == 0, "status after free full");
    CHECK(mem.total_free == usable && mem.max_block == usable,
          "full pool should be reclaimed");
    CHECK(validate_pool(&mem, 1), "invariants after full pool cycle");
}

static void test_alloc_min_split(void)
{
    static _Alignas(64) uint8_t pool[256];
    QMem mem;
    memset(pool, 0, sizeof(pool));

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 64, 0x55, NULL) == 0,
          "init with min_split 64");
    size_t hdr = hdr_size(&mem);
    size_t usable = pool_bytes(&mem);

    /* Choose a request that leaves a remainder below min_split. */
    size_t total = usable - 48; /* aligned to 8, remainder 48 < 64 */
    CHECK((total % 8) == 0 && total > hdr, "test precondition");
    void *p = qmem_alloc(&mem, total - hdr);
    CHECK(p != NULL, "allocation leaving too-small remainder should succeed");
    CHECK(mem.total_free == 0,
          "remainder below min_split should be absorbed by the block");
    CHECK(validate_pool(&mem, 0), "no tiny free block should exist");
    CHECK(qmem_free(&mem, p) == 0, "free absorbed block");
    CHECK(qmem_status(&mem) == 0, "status after free");
    CHECK(mem.total_free == usable && mem.max_block == usable,
          "absorbed space must return on free");
    CHECK(validate_pool(&mem, 1), "invariants after min_split cycle");

    /* Remainder at or above min_split must be split into a free block. */
    total = 128;
    void *q = qmem_alloc(&mem, total - hdr);
    CHECK(q != NULL, "splittable allocation should succeed");
    CHECK(mem.total_free == usable - total,
          "split remainder should remain free");
    CHECK(validate_pool(&mem, 0), "split remainder block invariants");

    /* First fit may split the free remainder further. */
    void *r = qmem_alloc(&mem, 16);
    CHECK(r != NULL, "alloc from remainder should succeed");
    CHECK((uint8_t *)r >= (uint8_t *)q + total,
          "new allocation should come from remainder");
    CHECK(qmem_free(&mem, q) == 0, "free base block");
    CHECK(qmem_free(&mem, r) == 0, "free remainder block");
    CHECK(qmem_status(&mem) == 0, "status after freeing all");
    CHECK(mem.total_free == usable && mem.max_block == usable,
          "merged pool restored");
    CHECK(validate_pool(&mem, 1), "invariants after merging");
}

/* ---------- Free tests ---------- */

static void test_free_invalid(void)
{
    static _Alignas(64) uint8_t pool[1024];
    static uint8_t external[128];
    QMem mem;

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init should succeed");
    CHECK(qmem_free(NULL, pool) != 0, "free with NULL mem should fail");
    CHECK(qmem_free(&mem, NULL) != 0, "free NULL pointer should fail");
    CHECK(qmem_free(&mem, external) != 0,
          "free external pointer should fail");
    CHECK(qmem_free(&mem, mem.pool_start) != 0,
          "free pool start header pointer should fail");
    CHECK(qmem_free(&mem, (uint8_t *)mem.pool_start + hdr_size(&mem) / 2) != 0,
          "free pointer inside header should fail");
    CHECK(qmem_free(&mem, mem.pool_end) != 0,
          "free pool_end pointer should fail");
    CHECK(qmem_free(&mem, (uint8_t *)mem.pool_end + 8) != 0,
          "free pointer past pool should fail");

    void *p = qmem_alloc(&mem, 200);
    CHECK(p != NULL, "allocation should succeed");
    fill_pattern((uint8_t *)p, 200, 9);
    CHECK(qmem_free(&mem, (uint8_t *)p + 1) != 0,
          "free shifted pointer should fail");
    CHECK(qmem_free(&mem, (uint8_t *)p + 16) != 0,
          "free interior pointer should fail");
    CHECK(check_pattern((uint8_t *)p, 200, 9),
          "invalid free must not modify block data");
    CHECK(qmem_free(&mem, p) == 0, "valid free should succeed");
    CHECK(qmem_free(&mem, p) != 0, "double free should fail");
    CHECK(qmem_free(&mem, (uint8_t *)p + 1) != 0,
          "free after free shifted should fail");
    CHECK(qmem_status(&mem) == 0, "status after invalid frees");
    CHECK(mem.total_free == pool_bytes(&mem),
          "invalid frees must not corrupt accounting");
    CHECK(validate_pool(&mem, 1), "invariants after invalid free tests");

    /* Wrong magic must reject a pointer */
    void *q = qmem_alloc(&mem, 64);
    CHECK(q != NULL, "alloc for magic test");
    mem.magic = 0xAA;
    CHECK(qmem_free(&mem, q) != 0,
          "free with mismatched magic should fail");
    mem.magic = 0x55;
    CHECK(qmem_free(&mem, q) == 0,
          "free after restoring magic should succeed");
    CHECK(validate_pool(&mem, 0), "invariants after magic test");
}

static void test_free_merge_orders(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;

    for(int order = 0; order < 4; order++) {
        CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
              "init for merge order test");
        void *p[4];
        for(int i = 0; i < 4; i++) {
            p[i] = qmem_alloc(&mem, 64);
            CHECK(p[i] != NULL, "merge test allocation");
            if(p[i]) {
                fill_pattern((uint8_t *)p[i], 64, (uint8_t)(i + order * 10));
            }
        }
        int free_order[4];
        if(order == 0) { free_order[0]=0; free_order[1]=1; free_order[2]=2; free_order[3]=3; }
        else if(order == 1) { free_order[0]=3; free_order[1]=2; free_order[2]=1; free_order[3]=0; }
        else if(order == 2) { free_order[0]=1; free_order[1]=2; free_order[2]=0; free_order[3]=3; }
        else { free_order[0]=2; free_order[1]=0; free_order[2]=3; free_order[3]=1; }

        for(int i = 0; i < 4; i++) {
            int idx = free_order[i];
            CHECK(check_pattern((uint8_t *)p[idx], 64,
                                (uint8_t)(idx + order * 10)),
                  "data intact before free");
            CHECK(qmem_free(&mem, p[idx]) == 0, "free should succeed");
            CHECK(validate_pool(&mem, 0),
                  "invariants after each free");
        }
        CHECK(qmem_status(&mem) == 0, "status after all frees");
        CHECK(mem.total_free == pool_bytes(&mem) &&
              mem.max_block == pool_bytes(&mem),
              "all blocks should coalesce into full pool");
        CHECK(mem.blocks->size == pool_bytes(&mem) && mem.blocks->next == NULL,
              "pool should be a single free block");
        CHECK(validate_pool(&mem, 1), "final invariants");
    }
}

static void test_free_all_permutations(void)
{
    static _Alignas(64) uint8_t pool[2048];

    for(int a = 0; a < 4; a++) {
        for(int b = 0; b < 4; b++) {
            if(b == a) continue;
            for(int c = 0; c < 4; c++) {
                if(c == a || c == b) continue;
                int d = 6 - a - b - c;
                int order[4] = { a, b, c, d };
                QMem mem;
                CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
                      "init permutation test");
                void *ptrs[4];
                for(int i = 0; i < 4; i++) {
                    ptrs[i] = qmem_alloc(&mem, 128);
                    CHECK(ptrs[i] != NULL, "permutation allocation");
                    if(ptrs[i]) {
                        fill_pattern((uint8_t *)ptrs[i], 128, (uint8_t)i);
                    }
                }
                for(int i = 0; i < 4; i++) {
                    int idx = order[i];
                    CHECK(qmem_free(&mem, ptrs[idx]) == 0,
                          "permutation free should succeed");
                    CHECK(validate_pool(&mem, 0),
                          "invariants after permutation free");
                }
                CHECK(qmem_status(&mem) == 0, "status after permutation free");
                CHECK(mem.total_free == pool_bytes(&mem) &&
                      mem.max_block == pool_bytes(&mem) &&
                      mem.blocks->next == NULL,
                      "all permutations should restore single free block");
                CHECK(validate_pool(&mem, 1), "final permutation invariants");
            }
        }
    }
}

/* ---------- Realloc tests ---------- */

static void test_realloc_basic(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for realloc basic");

    /* NULL ptr behaves as alloc */
    void *p = qmem_realloc(&mem, NULL, 100);
    CHECK(p != NULL, "realloc(NULL, size) should allocate");
    CHECK(validate_pool(&mem, 0), "invariants after realloc alloc");
    fill_pattern((uint8_t *)p, 100, 3);

    /* Same size should return the same pointer */
    size_t free_before = mem.total_free;
    void *same = qmem_realloc(&mem, p, 100);
    CHECK(same == p, "realloc same size should return same pointer");
    CHECK(mem.total_free == free_before,
          "realloc same size should not change free space");
    CHECK(check_pattern((uint8_t *)p, 100, 3), "same size data preserved");

    /* Zero size frees and returns NULL */
    CHECK(qmem_realloc(&mem, p, 0) == NULL,
          "realloc to size 0 should return NULL");
    CHECK(qmem_status(&mem) == 0, "status after realloc free");
    CHECK(mem.total_free == pool_bytes(&mem),
          "realloc to size 0 should free block");
    CHECK(validate_pool(&mem, 1), "invariants after realloc free");

    /* Invalid pointer must be rejected */
    uint8_t external[64];
    CHECK(qmem_realloc(&mem, external, 32) == NULL,
          "realloc external pointer should fail");
    CHECK(qmem_realloc(&mem, external, 0) == NULL,
          "realloc external pointer to 0 should return NULL");
    CHECK(qmem_realloc(NULL, NULL, 16) == NULL,
          "realloc with NULL mem should fail");
    CHECK(validate_pool(&mem, 0), "invariants after invalid realloc");
}

static void test_realloc_shrink(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for realloc shrink");

    void *p = qmem_alloc(&mem, 200);
    CHECK(p != NULL, "alloc before shrink");
    fill_pattern((uint8_t *)p, 200, 7);
    size_t free_before = mem.total_free;

    void *q = qmem_realloc(&mem, p, 64);
    CHECK(q == p, "shrinking should keep the same pointer");
    CHECK(check_pattern((uint8_t *)q, 64, 7),
          "shrunk data should be preserved");
    CHECK(mem.total_free > free_before,
          "shrinking should return excess space to free list");
    CHECK(validate_pool(&mem, 0), "invariants after shrink");

    /* Allocate from returned space */
    void *r = qmem_alloc(&mem, 64);
    CHECK(r != NULL, "should allocate from shrink remainder");
    CHECK((uint8_t *)r >= (uint8_t *)p + hdr_size(&mem) + 64,
          "remainder should be after shrunk block");
    CHECK(qmem_free(&mem, r) == 0, "free shrink remainder alloc");
    CHECK(qmem_free(&mem, q) == 0, "free shrunk block");
    CHECK(qmem_status(&mem) == 0, "status after shrink cycle");
    CHECK(mem.total_free == pool_bytes(&mem),
          "shrink cycle should reclaim all memory");
    CHECK(validate_pool(&mem, 1), "invariants after shrink cycle");

    /* Shrink where remainder is below min_split keeps block size */
    static _Alignas(64) uint8_t pool2[512];
    CHECK(qmem_init(&mem, pool2, sizeof(pool2), 8, 128, 0x55, NULL) == 0,
          "init with large min_split");
    void *s = qmem_alloc(&mem, 200);
    CHECK(s != NULL, "alloc for no-split shrink");
    size_t free_s = mem.total_free;
    void *s2 = qmem_realloc(&mem, s, 190);
    CHECK(s2 == s, "small shrink should keep pointer");
    CHECK(mem.total_free == free_s,
          "below-min_split shrink should not split block");
    CHECK(qmem_free(&mem, s2) == 0, "free no-split shrink block");
    CHECK(validate_pool(&mem, 0), "invariants no-split shrink");
}

static void test_realloc_grow_in_place(void)
{
    static _Alignas(64) uint8_t pool[2048];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for realloc in-place grow");

    void *a = qmem_alloc(&mem, 100);
    void *b = qmem_alloc(&mem, 300);
    void *c = qmem_alloc(&mem, 100);
    CHECK(a && b && c, "allocations for in-place grow");
    fill_pattern((uint8_t *)a, 100, 11);
    fill_pattern((uint8_t *)b, 300, 12);
    fill_pattern((uint8_t *)c, 100, 13);

    /* Free b, then grow a into its space */
    CHECK(qmem_free(&mem, b) == 0, "free middle block");
    size_t free_before = mem.total_free;
    void *a2 = qmem_realloc(&mem, a, 250);
    CHECK(a2 == a, "realloc should expand into next free block in place");
    CHECK(check_pattern((uint8_t *)a2, 100, 11),
          "in-place grow preserves data");
    CHECK(mem.total_free < free_before,
          "in-place grow consumes free space");
    CHECK(check_pattern((uint8_t *)c, 100, 13),
          "neighbor block remains intact");
    CHECK(validate_pool(&mem, 0), "invariants after in-place grow");

    /* Grow again with a smaller increase causing a split of the remainder */
    size_t free_mid = mem.total_free;
    void *a3 = qmem_realloc(&mem, a2, 350);
    CHECK(a3 == a2, "second in-place grow keeps pointer");
    CHECK(mem.total_free < free_mid, "second grow consumes more space");
    CHECK(check_pattern((uint8_t *)a3, 100, 11),
          "data still preserved after split remainder");
    CHECK(validate_pool(&mem, 0), "invariants after split grow");

    CHECK(qmem_free(&mem, a3) == 0, "free grown block");
    CHECK(qmem_free(&mem, c) == 0, "free neighbor");
    CHECK(qmem_status(&mem) == 0, "status after in-place tests");
    CHECK(mem.total_free == pool_bytes(&mem),
          "all memory reclaimed after in-place tests");
    CHECK(validate_pool(&mem, 1), "final in-place invariants");
}

static void test_realloc_move_and_failure(void)
{
    static _Alignas(64) uint8_t pool[2048];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for realloc move");

    void *a = qmem_alloc(&mem, 100);
    void *b = qmem_alloc(&mem, 100);
    void *c = qmem_alloc(&mem, 100);
    CHECK(a && b && c, "allocations for move test");
    fill_pattern((uint8_t *)a, 100, 21);
    fill_pattern((uint8_t *)b, 100, 22);
    fill_pattern((uint8_t *)c, 100, 23);

    /* Next block is used; growth must move a to the tail free block */
    void *a2 = qmem_realloc(&mem, a, 300);
    CHECK(a2 != NULL, "realloc grow with move should succeed");
    CHECK(a2 != a, "realloc should move when next block is in use");
    CHECK(check_pattern((uint8_t *)a2, 100, 21),
          "moved data should be preserved");
    CHECK(check_pattern((uint8_t *)b, 100, 22) &&
          check_pattern((uint8_t *)c, 100, 23),
          "other blocks intact after move");
    CHECK(validate_pool(&mem, 0), "invariants after move realloc");

    /* Old block should be reusable */
    void *reuse = qmem_alloc(&mem, 100);
    CHECK(reuse != NULL, "freed old block should be allocatable");
    CHECK(validate_pool(&mem, 0), "invariants after reuse");

    /* Strink back and grow across move path */
    void *s = qmem_realloc(&mem, a2, 64);
    CHECK(s == a2, "shrink after move keeps pointer");
    CHECK(check_pattern((uint8_t *)s, 64, 21),
          "data preserved after shrink");

    CHECK(qmem_free(&mem, reuse) == 0, "free reuse block");
    CHECK(qmem_free(&mem, b) == 0, "free b");
    CHECK(qmem_free(&mem, c) == 0, "free c");
    CHECK(qmem_free(&mem, s) == 0, "free moved shrunk block");
    CHECK(qmem_status(&mem) == 0, "status after move tests");
    CHECK(mem.total_free == pool_bytes(&mem),
          "all memory reclaimed after move tests");
    CHECK(validate_pool(&mem, 1), "final invariants after move tests");

    /* Force failure on a dedicated pool: fill all remaining free space and
       then ask a block to grow beyond total free capacity. */
    static _Alignas(64) uint8_t fpool[512];
    QMem fmem;
    memset(fpool, 0, sizeof(fpool));
    CHECK(qmem_init(&fmem, fpool, sizeof(fpool), 8, 16, 0x55, NULL) == 0,
          "init failure test pool");
    void *keep = qmem_alloc(&fmem, 100);
    CHECK(keep != NULL, "alloc kept block");
    fill_pattern((uint8_t *)keep, 100, 31);
    size_t free_now = fmem.total_free;
    void *fill1 = qmem_alloc(&fmem, free_now - hdr_size(&fmem));
    CHECK(fill1 != NULL, "fill all remaining pool space");
    CHECK(fmem.total_free == 0, "pool should be completely used");
    void *fail = qmem_realloc(&fmem, keep, 200);
    CHECK(fail == NULL, "impossible grow should fail");
    CHECK(fmem.total_free == 0,
          "failed realloc must not change free space");
    CHECK(check_pattern((uint8_t *)keep, 100, 31),
          "failed realloc must preserve original data");
    CHECK(qmem_free(&fmem, keep) == 0, "original block remains freeable");
    CHECK(qmem_free(&fmem, fill1) == 0, "free fill block");
    CHECK(qmem_status(&fmem) == 0, "status after failure test");
    CHECK(fmem.total_free == pool_bytes(&fmem),
          "all blocks reclaimed after failure test");
    CHECK(validate_pool(&fmem, 1), "final invariants after failure test");
}

static void test_realloc_overflow_and_sequence(void)
{
    static _Alignas(64) uint8_t pool[2048];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for realloc overflow");

    void *p = qmem_alloc(&mem, 64);
    CHECK(p != NULL, "alloc for overflow realloc");
    fill_pattern((uint8_t *)p, 64, 41);
    size_t free_before = mem.total_free;

    CHECK(qmem_realloc(&mem, p, SIZE_MAX) == NULL,
          "realloc SIZE_MAX should fail");
    CHECK(qmem_realloc(&mem, p, SIZE_MAX - sizeof(QMemBlock)) == NULL,
          "realloc overflowing size should fail");
    CHECK(check_pattern((uint8_t *)p, 64, 41),
          "data preserved after failed overflowing realloc");
    CHECK(mem.total_free == free_before,
          "failed overflowing realloc keeps free accounting");
    CHECK(validate_pool(&mem, 0), "invariants after overflow realloc");

    void *cur = p;
    size_t cur_size = 64;
    uint8_t cur_tag = 41;
    size_t sizes[] = { 8, 128, 512, 1024, 32, 300, 17, 700, 1 };
    for(size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size_t new_size = sizes[i];
        uint8_t tag = (uint8_t)(50 + i);
        void *next = qmem_realloc(&mem, cur, new_size);
        CHECK(next != NULL, "realloc sequence should succeed");
        if(!next) {
            break;
        }
        size_t keep = cur_size < new_size ? cur_size : new_size;
        CHECK(check_pattern((uint8_t *)next, keep, cur_tag),
              "realloc sequence preserves min(old,new) bytes");
        fill_pattern((uint8_t *)next, new_size, tag);
        cur = next;
        cur_size = new_size;
        cur_tag = tag;
        CHECK(validate_pool(&mem, 0), "invariants after realloc sequence step");
    }
    CHECK(qmem_free(&mem, cur) == 0, "free realloc sequence result");
    CHECK(qmem_status(&mem) == 0, "status after realloc sequence");
    CHECK(mem.total_free == pool_bytes(&mem),
          "all memory reclaimed after sequence");
    CHECK(validate_pool(&mem, 1), "final sequence invariants");
}

/* ---------- Defrag and status tests ---------- */

static void test_defrag_and_status(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    memset(pool, 0, sizeof(pool));
    CHECK(qmem_defrag(NULL) != 0, "defrag NULL should fail");
    CHECK(qmem_status(NULL) != 0, "status NULL should fail");

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, NULL) == 0,
          "init for defrag");
    void *a = qmem_alloc(&mem, 100);
    void *b = qmem_alloc(&mem, 200);
    void *c = qmem_alloc(&mem, 100);
    CHECK(a && b && c, "defrag test allocations");
    CHECK(qmem_free(&mem, b) == 0, "free middle block");
    CHECK(qmem_defrag(&mem) == 0, "defrag should succeed");
    CHECK(validate_pool(&mem, 1),
          "defrag should refresh max_block and keep accounting");
    CHECK(qmem_defrag(&mem) == 0, "defrag idempotent");
    CHECK(validate_pool(&mem, 1), "invariants after second defrag");

    /* Max block stale check: consume free block then refresh with status */
    void *d = qmem_alloc(&mem, 150);
    CHECK(d != NULL, "alloc from merged free block");
    CHECK(qmem_status(&mem) == 0, "status refresh");
    CHECK(validate_pool(&mem, 1), "status refreshes max_block");

    CHECK(qmem_free(&mem, a) == 0 && qmem_free(&mem, c) == 0 &&
          qmem_free(&mem, d) == 0,
          "free remaining blocks");
    CHECK(qmem_status(&mem) == 0, "status after freeing all");
    CHECK(mem.total_free == pool_bytes(&mem) &&
          mem.max_block == pool_bytes(&mem),
          "status reports full pool free");
    CHECK(validate_pool(&mem, 1), "final stats invariants");
}

/* ---------- Lock callback tests ---------- */

static void test_lock_callback(void)
{
    static _Alignas(64) uint8_t pool[1024];
    QMem mem;
    reset_lock_stats();
    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 16, 0x55, test_lock_cb) == 0,
          "init with lock callback");

    void *a = qmem_alloc(&mem, 100);
    void *b = qmem_alloc(&mem, 100);
    CHECK(a && b, "locked allocations succeed");
    CHECK(qmem_alloc(&mem, 0) == NULL, "zero alloc rejected before lock");
    CHECK(qmem_alloc(&mem, SIZE_MAX) == NULL, "oversized alloc fails locked");
    void *c = qmem_realloc(&mem, a, 200);
    CHECK(c != NULL, "locked realloc grow succeeds");
    void *d = qmem_realloc(&mem, c, 50);
    CHECK(d == c, "locked realloc shrink succeeds");
    CHECK(qmem_free(&mem, NULL) != 0, "free NULL rejected before lock");
    CHECK(qmem_free(&mem, b) == 0, "locked free succeeds");
    CHECK(qmem_free(&mem, b) != 0, "locked double free fails");
    CHECK(qmem_defrag(&mem) == 0, "locked defrag succeeds");
    CHECK(qmem_status(&mem) == 0, "locked status succeeds");
    uint8_t external[16];
    CHECK(qmem_realloc(&mem, external, 16) == NULL,
          "locked invalid realloc fails");
    CHECK(qmem_realloc(&mem, d, 0) == NULL, "locked realloc free");
    CHECK(qmem_realloc(&mem, NULL, 32) != NULL,
          "locked realloc NULL alloc succeeds");
    CHECK(validate_pool(&mem, 0), "invariants after lock tests");

    CHECK(g_lock_events > 0 && (g_lock_events % 2) == 0,
          "lock/unlock calls should be paired");
    CHECK(g_lock_depth == 0, "lock must be fully released");
    CHECK(g_lock_violation == 0, "no nested lock or orphan unlock");
}

/* ---------- Multi-pool tests ---------- */

static void test_multi_pool(void)
{
    static _Alignas(64) uint8_t pool1[512];
    static _Alignas(64) uint8_t pool2[512];
    QMem mem1;
    QMem mem2;
    CHECK(qmem_init(&mem1, pool1, sizeof(pool1), 8, 16, 0x11, NULL) == 0,
          "init pool1");
    CHECK(qmem_init(&mem2, pool2, sizeof(pool2), 16, 32, 0x22, NULL) == 0,
          "init pool2");

    void *a = qmem_alloc(&mem1, 100);
    void *b = qmem_alloc(&mem2, 100);
    CHECK(a != NULL && b != NULL, "allocations in both pools");
    CHECK((uint8_t *)a >= pool1 && (uint8_t *)a < pool1 + sizeof(pool1),
          "pool1 allocation inside pool1");
    CHECK((uint8_t *)b >= pool2 && (uint8_t *)b < pool2 + sizeof(pool2),
          "pool2 allocation inside pool2");
    CHECK(qmem_free(&mem1, b) != 0,
          "cross-pool free should fail");
    CHECK(qmem_free(&mem2, a) != 0,
          "cross-pool free reverse should fail");
    CHECK(validate_pool(&mem1, 0) && validate_pool(&mem2, 0),
          "multi-pool invariants");
    CHECK(qmem_free(&mem1, a) == 0 && qmem_free(&mem2, b) == 0,
          "free own allocations");
    CHECK(validate_pool(&mem1, 0) && validate_pool(&mem2, 0),
          "multi-pool invariants after free");
}

/* ---------- Randomized stress test ---------- */

static uint32_t g_rng = 0x12345678u;

static uint32_t rng_next(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}

typedef struct {
    uint8_t *ptr;
    size_t size;
    uint8_t tag;
    int live;
} TestSlot;

static void test_stress_random(void)
{
    static _Alignas(64) uint8_t pool[4096];
    enum { SLOT_COUNT = 48, ITERATIONS = 4000 };
    QMem mem;
    TestSlot slots[SLOT_COUNT];
    memset(slots, 0, sizeof(slots));
    g_rng = 0x12345678u;

    CHECK(qmem_init(&mem, pool, sizeof(pool), 8, 24, 0xA5, NULL) == 0,
          "init stress pool");
    size_t usable = pool_bytes(&mem);
    int failed = 0;

    for(int iter = 0; iter < ITERATIONS && !failed; iter++) {
        uint32_t r = rng_next();
        int op = (int)(r % 100);
        int live_count = 0;
        for(int i = 0; i < SLOT_COUNT; i++) {
            if(slots[i].live) {
                live_count++;
            }
        }

        if(op < 45 || live_count == 0) {
            /* allocate into a free slot */
            int idx = -1;
            for(int i = 0; i < SLOT_COUNT; i++) {
                if(!slots[i].live) {
                    idx = i;
                    break;
                }
            }
            if(idx >= 0) {
                size_t size = 1 + (rng_next() % 280);
                uint8_t *p = (uint8_t *)qmem_alloc(&mem, size);
                if(p != NULL) {
                    if((uintptr_t)p % mem.align != 0 ||
                       p < (uint8_t *)mem.pool_start ||
                       p + size > (uint8_t *)mem.pool_end) {
                        printf("    stress: alloc returned invalid range\n");
                        failed = 1;
                        break;
                    }
                    for(int i = 0; i < SLOT_COUNT; i++) {
                        if(!slots[i].live) continue;
                        uint8_t *s = slots[i].ptr;
                        uint8_t *e = s + slots[i].size;
                        if(!(p + size <= s || p >= e)) {
                            printf("    stress: overlapping allocations\n");
                            failed = 1;
                            break;
                        }
                    }
                    if(failed) break;
                    slots[idx].ptr = p;
                    slots[idx].size = size;
                    slots[idx].tag = (uint8_t)(iter + idx);
                    slots[idx].live = 1;
                    fill_pattern(p, size, slots[idx].tag);
                }
            }
        } else if(op < 75) {
            /* free a live slot */
            int start = (int)(rng_next() % SLOT_COUNT);
            for(int n = 0; n < SLOT_COUNT; n++) {
                int idx = (start + n) % SLOT_COUNT;
                if(!slots[idx].live) continue;
                if(!check_pattern(slots[idx].ptr, slots[idx].size,
                                  slots[idx].tag)) {
                    printf("    stress: data corrupted before free\n");
                    failed = 1;
                    break;
                }
                if(qmem_free(&mem, slots[idx].ptr) != 0) {
                    printf("    stress: free failed for live block\n");
                    failed = 1;
                    break;
                }
                slots[idx].live = 0;
                break;
            }
        } else {
            /* realloc a live slot */
            int start = (int)(rng_next() % SLOT_COUNT);
            for(int n = 0; n < SLOT_COUNT; n++) {
                int idx = (start + n) % SLOT_COUNT;
                if(!slots[idx].live) continue;
                size_t old_size = slots[idx].size;
                size_t new_size = 1 + (rng_next() % 350);
                uint8_t old_tag = slots[idx].tag;
                if(!check_pattern(slots[idx].ptr, old_size, old_tag)) {
                    printf("    stress: data corrupted before realloc\n");
                    failed = 1;
                    break;
                }
                uint8_t *np = (uint8_t *)qmem_realloc(&mem, slots[idx].ptr,
                                                       new_size);
                if(np == NULL) {
                    if(!check_pattern(slots[idx].ptr, old_size, old_tag)) {
                        printf("    stress: failed realloc corrupted data\n");
                        failed = 1;
                        break;
                    }
                } else {
                    size_t keep = old_size < new_size ? old_size : new_size;
                    if(!check_pattern(np, keep, old_tag)) {
                        printf("    stress: realloc lost data\n");
                        failed = 1;
                        break;
                    }
                    if((uintptr_t)np % mem.align != 0 ||
                       np < (uint8_t *)mem.pool_start ||
                       np + new_size > (uint8_t *)mem.pool_end) {
                        printf("    stress: realloc returned invalid range\n");
                        failed = 1;
                        break;
                    }
                    for(int i = 0; i < SLOT_COUNT; i++) {
                        if(i == idx || !slots[i].live) continue;
                        uint8_t *s = slots[i].ptr;
                        uint8_t *e = s + slots[i].size;
                        if(!(np + new_size <= s || np >= e)) {
                            printf("    stress: realloc caused overlap\n");
                            failed = 1;
                            break;
                        }
                    }
                    if(failed) break;
                    slots[idx].ptr = np;
                    slots[idx].size = new_size;
                    slots[idx].tag = (uint8_t)(old_tag + 1);
                    fill_pattern(np, new_size, slots[idx].tag);
                }
                break;
            }
        }

        if(iter % 25 == 0) {
            if(qmem_status(&mem) != 0 || !validate_pool(&mem, 1)) {
                printf("    stress: validation failed at iter %d\n", iter);
                failed = 1;
                break;
            }
        } else if(!validate_pool(&mem, 0)) {
            printf("    stress: structure validation failed at iter %d\n", iter);
            failed = 1;
            break;
        }
    }

    CHECK(!failed, "randomized stress workload must keep invariants");
    if(failed) {
        return;
    }

    /* Free everything remaining */
    for(int i = 0; i < SLOT_COUNT; i++) {
        if(slots[i].live) {
            CHECK(check_pattern(slots[i].ptr, slots[i].size, slots[i].tag),
                  "stress final data intact");
            CHECK(qmem_free(&mem, slots[i].ptr) == 0,
                  "stress final free succeeds");
            slots[i].live = 0;
        }
    }
    CHECK(qmem_status(&mem) == 0, "stress final status");
    CHECK(mem.total_free == usable && mem.max_block == usable,
          "stress should reclaim entire pool");
    CHECK(mem.blocks->next == NULL, "stress should coalesce into one block");
    CHECK(validate_pool(&mem, 1), "stress final invariants");
}

/* ---------- Main ---------- */

int main(void)
{
    printf("QMem test suite (QMEM_LIBC_UNDEPENDENT=%s)\n",
#ifdef QMEM_LIBC_UNDEPENDENT
           "1"
#else
           "0"
#endif
    );

    RUN_TEST(test_init_valid);
    RUN_TEST(test_init_invalid);
    RUN_TEST(test_init_alignment_and_clamping);
    RUN_TEST(test_alignment_all);
    RUN_TEST(test_alloc_basic_and_limits);
    RUN_TEST(test_alloc_min_split);
    RUN_TEST(test_free_invalid);
    RUN_TEST(test_free_merge_orders);
    RUN_TEST(test_free_all_permutations);
    RUN_TEST(test_realloc_basic);
    RUN_TEST(test_realloc_shrink);
    RUN_TEST(test_realloc_grow_in_place);
    RUN_TEST(test_realloc_move_and_failure);
    RUN_TEST(test_realloc_overflow_and_sequence);
    RUN_TEST(test_defrag_and_status);
    RUN_TEST(test_lock_callback);
    RUN_TEST(test_multi_pool);
    RUN_TEST(test_stress_random);

    printf("\nTests: %d, Checks: %d, Failed checks: %d, Failed tests: %d\n",
           g_tests, g_checks, g_failed, g_tests_failed);
    if(g_failed == 0) {
        printf(COLOR_GREEN "All tests passed!" COLOR_RESET "\n");
    } else {
        printf(COLOR_RED "Some tests failed!" COLOR_RESET "\n");
    }
    return g_failed == 0 ? 0 : 1;
}

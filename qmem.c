/**
 * Author: luoqi
 * Created Date: 2026-01-12 00:12:3
 * Last Modified: 2026-12-22 23:50:54
 * Modified By: luoqi at <**@****>
 * Copyright (c) 2026 <*****>
 * Description:
 */
 
#include "qmem.h"

static inline size_t align_up(size_t size, size_t align)
{
    return (size + align - 1) & ~(align - 1);
}

/* Size of the metadata area at the start of every block. It is padded to
   mem->align so the payload returned to the caller is always aligned. */
static inline size_t block_header_size(const QMem *mem)
{
    return align_up(sizeof(QMemBlock), mem->align);
}

/* Total block size including header for a payload request.
   Returns 0 when the size calculation overflows. */
static inline size_t block_total_size(const QMem *mem, size_t size)
{
    size_t hdr = block_header_size(mem);
    if(size > SIZE_MAX - hdr) {
        return 0;
    }
    size_t payload = size + hdr;
    size_t total = align_up(payload, mem->align);
    if(total < payload) {
        return 0;
    }
    return total;
}

static inline int block_valid(QMem *mem, QMemBlock *block)
{
    if(!mem || !block || !mem->blocks) {
        return 0;
    }
    size_t hdr = block_header_size(mem);
    uintptr_t pool_start = (uintptr_t)mem->pool_start;
    uintptr_t pool_end = (uintptr_t)mem->pool_end;
    uintptr_t block_addr = (uintptr_t)block;
    if(pool_end <= pool_start || block_addr < pool_start ||
       block_addr >= pool_end || (block_addr & (mem->align - 1)) != 0) {
        return 0;
    }
    if((size_t)(pool_end - block_addr) < hdr) {
        return 0;
    }
    if(block->magic != mem->magic) {
        return 0;
    }
    if(block->size < hdr || block->size > (size_t)(pool_end - block_addr)) {
        return 0;
    }
    if((block->size & (mem->align - 1)) != 0) {
        return 0;
    }
    if(!block->used) {
        return 0;
    }
    return 1;
}

static inline QMemBlock *block_from_ptr(QMem *mem, void *ptr)
{
    if(!mem || !ptr || !mem->blocks) {
        return NULL;
    }
    size_t hdr = block_header_size(mem);
    uintptr_t pool_start = (uintptr_t)mem->pool_start;
    uintptr_t pool_end = (uintptr_t)mem->pool_end;
    uintptr_t ptr_addr = (uintptr_t)ptr;
    if(pool_end <= pool_start || ptr_addr < pool_start || ptr_addr >= pool_end ||
       (size_t)(ptr_addr - pool_start) < hdr) {
        return NULL;
    }
    QMemBlock *block = (QMemBlock *)(ptr_addr - hdr);
    return block_valid(mem, block) ? block : NULL;
}

#ifndef QMEM_LIBC_UNDEPENDENT

#include <string.h>
#define memcpy_ memcpy

#else

static void *memcpy_(void *dest, const void *src, size_t size)
{
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;

    /* Word copy is only safe when both pointers share the same misalignment. */
    if((((uintptr_t)d ^ (uintptr_t)s) & (sizeof(uint32_t) - 1)) == 0) {
        while((size > 0) && (((uintptr_t)d & (sizeof(uint32_t) - 1)) != 0)) {
            *d++ = *s++;
            size--;
        }
        while(size >= sizeof(uint32_t)) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += sizeof(uint32_t);
            s += sizeof(uint32_t);
            size -= sizeof(uint32_t);
        }
    }
    while(size--) {
        *d++ = *s++;
    }
    return dest;
}

#endif

/* Split block at new_size, remainder becomes a free block.
   Caller must ensure: block->size > new_size && (block->size - new_size) >= header_size */
static inline void block_split(QMemBlock *block, size_t new_size, uint8_t magic)
{
    QMemBlock *new_block = (QMemBlock *)((uint8_t *)block + new_size);
    new_block->size = block->size - new_size;
    new_block->used = 0;
    new_block->magic = magic;
    new_block->next = block->next;
    new_block->prev = block;
    if(block->next) {
        block->next->prev = new_block;
    }
    block->next = new_block;
    block->size = new_size;
}

/* Merge @p block with its immediate next block when the next block is free
   and physically contiguous. Caller must ensure @p block itself is free. */
static inline void block_merge_next(QMemBlock *block)
{
    QMemBlock *next = block->next;
    if(next && !next->used && ((uint8_t *)block + block->size == (uint8_t *)next)) {
        block->size += next->size;
        block->next = next->next;
        if(next->next) {
            next->next->prev = block;
        }
    }
}

static void *qmem_alloc_(QMem *mem, size_t size)
{
    if(!mem || (size == 0) || !mem->blocks) {
        return NULL;
    }

    size_t total_size = block_total_size(mem, size);
    if(total_size == 0) {
        return NULL;
    }
    /* Fast fail: no free block can satisfy the request when total free
       space is already smaller than the requested block. */
    if(total_size > mem->total_free) {
        return NULL;
    }

    size_t hdr = block_header_size(mem);
    QMemBlock *current = mem->blocks;

    // first fit
    while(current) {
        if(!current->used && current->size >= total_size) {
            if(((current->size - total_size) >= mem->min_split) &&
               ((current->size - total_size) >= hdr)) {
                block_split(current, total_size, mem->magic);
            }

            current->used = 1;
            mem->total_free -= current->size;
            return (void *)((uint8_t *)current + hdr);
        }
        current = current->next;
    }
    return NULL;
}

static int qmem_free_(QMem *mem, void *ptr)
{
    if(!mem || !ptr) {
        return -1;
    }

    QMemBlock *header = block_from_ptr(mem, ptr);
    if(!header) {
        return -1;
    }

    size_t freed_size = header->size;
    header->used = 0;

    // merge with prev
    if(header->prev && !header->prev->used &&
        ((uint8_t *)header->prev + header->prev->size == (uint8_t *)header)) {
        header->prev->size += header->size;
        header->prev->next = header->next;
        if(header->next) {
            header->next->prev = header->prev;
        }
        header = header->prev;
    }

    // merge with next
    block_merge_next(header);
    mem->total_free += freed_size;
    return 0;
}

int qmem_init(QMem *mem, void *mempool, size_t size, size_t align, size_t min_split, uint8_t magic, void (*lock)(bool))
{
    if(!mem) {
        return -1;
    }
    *mem = (QMem){ 0 };
    if(!mempool) {
        return -1;
    }
    if(align == 0 || (align & (align - 1)) != 0) {
        return -1;
    }
    if(align < sizeof(void *) || align < _Alignof(QMemBlock)) {
        size_t min_align = (sizeof(void *) > _Alignof(QMemBlock)) ?
                           sizeof(void *) : _Alignof(QMemBlock);
        align = min_align;
    }

    uintptr_t mem_addr = (uintptr_t)mempool;
    uintptr_t base = align_up(mem_addr, align);
    if(base < mem_addr) {
        return -1;
    }
    size_t adjust = (size_t)(base - mem_addr);
    if(size < adjust) {
        return -1;
    }
    size = (size - adjust) & ~(size_t)(align - 1);
    if(size > SIZE_MAX - (size_t)base) {
        return -1;
    }

    size_t hdr = align_up(sizeof(QMemBlock), align);
    if(size < hdr) {
        return -1;
    }
    if(min_split < hdr) {
        min_split = hdr;
    }
    if(min_split > size) {
        min_split = size;
    }

    mem->align = align;
    mem->min_split = min_split;
    mem->magic = magic;
    mem->max_block = size;
    mem->total_free = size;
    mem->blocks = (QMemBlock *)base;
    mem->pool_start = (void *)base;
    mem->pool_end = (void *)(base + size);
    mem->blocks->size = size;
    mem->blocks->used = 0;
    mem->blocks->next = NULL;
    mem->blocks->prev = NULL;
    mem->blocks->magic = magic;
    mem->lock = lock;
    return 0;
}

void *qmem_alloc(QMem *mem, size_t size)
{
    if(!mem || (size == 0) || !mem->blocks) {
        return NULL;
    }
    if(mem->lock) {
        mem->lock(true);
    }
    void *ret = qmem_alloc_(mem, size);
    if(mem->lock) {
        mem->lock(false);
    }
    return ret;
}

void *qmem_realloc(QMem *mem, void *ptr, size_t size)
{
    if(!mem) {
        return NULL;
    }

    if(mem->lock) {
        mem->lock(true);
    }

    void *ret = NULL;

    if(ptr == NULL) {
        ret = qmem_alloc_(mem, size);
        goto done;
    }

    if(size == 0) {
        qmem_free_(mem, ptr);
        ret = NULL;
        goto done;
    }

    QMemBlock *header = block_from_ptr(mem, ptr);
    if(!header) {
        goto done;
    }

    size_t total_size = block_total_size(mem, size);
    if(total_size == 0) {
        goto done;
    }
    size_t hdr = block_header_size(mem);

    if(header->size >= total_size) {
        // Shrink: split and return excess to free list
        if(((header->size - total_size) >= mem->min_split) &&
           ((header->size - total_size) >= hdr)) {
            block_split(header, total_size, mem->magic);
            mem->total_free += header->next->size;
            block_merge_next(header->next);
        }
        ret = ptr;
        goto done;
    }

    size_t need = total_size - header->size;
    /* Fast fail when even the total free space cannot cover the growth. */
    if(need > mem->total_free) {
        goto done;
    }

    // Try expanding in place into an adjacent free next block
    QMemBlock *next = header->next;
    if(next && !next->used && ((uint8_t *)header + header->size == (uint8_t *)next) &&
       (next->size >= need)) {
        mem->total_free -= next->size;
        header->size += next->size;
        header->next = next->next;
        if(header->next) {
            header->next->prev = header;
        }
        if(((header->size - total_size) >= mem->min_split) &&
           ((header->size - total_size) >= hdr)) {
            block_split(header, total_size, mem->magic);
            mem->total_free += header->next->size;
            block_merge_next(header->next);
        }
        ret = ptr;
        goto done;
    }

    size_t old_payload_size = header->size - hdr;

    // Allocate new block without re-acquiring lock
    void *new_ptr = qmem_alloc_(mem, size);
    if(new_ptr == NULL) {
        goto done;
    }

    // Copy only the user-requested original data size (not full block payload)
    // Note: original user size is unknown, so we use min(old_payload, new_size)
    size_t copy_size = (old_payload_size < size) ? old_payload_size : size;
    memcpy_(new_ptr, ptr, copy_size);

    // Free old block without re-acquiring lock
    qmem_free_(mem, ptr);

    ret = new_ptr;

done:
    if(mem->lock) {
        mem->lock(false);
    }
    return ret;
}

int qmem_free(QMem *mem, void *ptr)
{
    if(!mem || !ptr) {
        return -1;
    }
    if(mem->lock) {
        mem->lock(true);
    }
    int ret = qmem_free_(mem, ptr);
    if(mem->lock) {
        mem->lock(false);
    }
    return ret;
}

int qmem_defrag(QMem *mem)
{
    if(!mem || !mem->blocks) {
        return -1;
    }
    if(mem->lock) {
        mem->lock(true);
    }
    /* Merge adjacent free blocks and refresh max_block in a single pass. */
    mem->max_block = 0;
    QMemBlock *current = mem->blocks;
    while(current) {
        if(!current->used) {
            while(current->next && !current->next->used &&
                  ((uint8_t *)current + current->size == (uint8_t *)current->next)) {
                block_merge_next(current);
            }
            if(current->size > mem->max_block) {
                mem->max_block = current->size;
            }
        }
        current = current->next;
    }
    if(mem->lock) {
        mem->lock(false);
    }
    return 0;
}

int qmem_status(QMem *mem)
{
    if(!mem || !mem->blocks) {
        return -1;
    }
    if(mem->lock) {
        mem->lock(true);
    }
    size_t total_free = 0;
    size_t max_block = 0;

    QMemBlock *current = mem->blocks;
    while(current) {
        if(!current->used) {
            total_free += current->size;
            if(current->size > max_block) {
                max_block = current->size;
            }
        }
        current = current->next;
    }
    mem->total_free = total_free;
    mem->max_block = max_block;
    if(mem->lock) {
        mem->lock(false);
    }
    return 0;
}

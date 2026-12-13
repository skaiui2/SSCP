#ifndef BITMAP_H
#define BITMAP_H

#include <stdint.h>

#define BITMAP_WORD_BITS 32U

static inline int bitmap_clz32(uint32_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clz(x);
#else
    int n = 0;

    while ((x & 0x80000000U) == 0) {
        x <<= 1;
        n++;
    }
    return n;
#endif
}

static inline void bitmap_set(uint32_t *map, uint32_t bit)
{
    map[bit >> 5] |= 1U << (bit & 31U);
}

static inline int bitmap_test(const uint32_t *map, uint32_t nbits, uint32_t bit)
{
    if (bit >= nbits)
        return 0;
    return (map[bit >> 5] & (1U << (bit & 31U))) != 0;
}

/*
 * Find the highest set bit in [0, nbits), or -1 if none.
 */
static inline int bitmap_last_bit(const uint32_t *map, uint32_t nbits)
{
    uint32_t word_idx;
    uint32_t tail_bits;
    uint32_t word;

    if (nbits == 0)
        return -1;

    word_idx = (nbits - 1U) >> 5;
    tail_bits = nbits & 31U;
    word = map[word_idx];

    if (tail_bits != 0)
        word &= (1U << tail_bits) - 1U;
    if (word != 0)
        return (int)(word_idx << 5) + 31 - bitmap_clz32(word);

    while (word_idx > 0) {
        word_idx--;
        if (map[word_idx] != 0)
            return (int)(word_idx << 5) + 31 - bitmap_clz32(map[word_idx]);
    }

    return -1;
}

#endif

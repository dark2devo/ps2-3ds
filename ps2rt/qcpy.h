/* qcpy: memcpy for the queues' bulk copies (records, GIF data, vectors):
 * both pointers word aligned. On the 3DS's ARM11 a loop of 8-register
 * LDM/STM: newlib's memcpy takes ~0.85 ticks a byte there (Azahar),
 * this 0.38. Elsewhere memcpy. */
#ifndef PS2RT_QCPY_H
#define PS2RT_QCPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline void qcpy(void *dst, const void *src, size_t n)
{
#if defined(__arm__) && !defined(__thumb__)
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    size_t k = n >> 5;
    if (k)
        __asm__ volatile("1: ldmia %1!, {r4-r10, ip}\n\t"
                         "stmia %0!, {r4-r10, ip}\n\t"
                         "subs %2, %2, #1\n\t"
                         "bne 1b"
                         : "+r"(d), "+r"(s), "+r"(k)
                         :
                         : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "ip",
                           "memory", "cc");
    if (n & 16)
        __asm__ volatile("ldmia %1!, {r4-r7}\n\t"
                         "stmia %0!, {r4-r7}"
                         : "+r"(d), "+r"(s)
                         :
                         : "r4", "r5", "r6", "r7", "memory");
    if (n & 15)
        memcpy(d, s, n & 15);
#else
    memcpy(dst, src, n);
#endif
}

#endif

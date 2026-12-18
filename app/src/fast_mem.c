/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * memcpy, memmove, memset and memcmp a word at a time.
 *
 * The toolchain's picolibc is built for size: all four went a byte per loop pass (3-4 cycles a
 * byte). The firmware copies and clears whole structures all the time - the 140-byte radio
 * payloads several times per Puck report and in the radio interrupt, the report compared with
 * the last one every loop pass - which made the radio interrupt ~70 us and a Puck report ~160 us
 * (v51.22 hwtest timing). Same results as the library's; only faster.
 *
 * Built with -O2 and without loop-to-library-call conversion (CMakeLists.txt), or GCC would turn
 * these loops back into calls to themselves. Words only where both pointers are 4-byte aligned
 * (after copying the bytes that bring them there), so no unaligned or multiple-word accesses.
 */
#include <stddef.h>
#include <stdint.h>

typedef uint32_t __attribute__((may_alias)) word_t;

static inline int same_phase(uintptr_t a, uintptr_t b)
{
	return ((a ^ b) & 3U) == 0U;
}

static void copy_forward(uint8_t *d, const uint8_t *s, size_t n)
{
	if(n >= 8U && same_phase((uintptr_t)d, (uintptr_t)s))
	{
		while(((uintptr_t)d & 3U) != 0U)
		{
			*d++ = *s++;
			n--;
		}
		word_t *dw = (word_t *)d;
		const word_t *sw = (const word_t *)s;

		while(n >= 16U)
		{
			word_t a = sw[0], b = sw[1], c = sw[2], e = sw[3];

			dw[0] = a;
			dw[1] = b;
			dw[2] = c;
			dw[3] = e;
			dw += 4;
			sw += 4;
			n -= 16U;
		}
		while(n >= 4U)
		{
			*dw++ = *sw++;
			n -= 4U;
		}
		d = (uint8_t *)dw;
		s = (const uint8_t *)sw;
	}
	while(n != 0U)
	{
		*d++ = *s++;
		n--;
	}
}

static void copy_backward(uint8_t *d, const uint8_t *s, size_t n)
{
	d += n;
	s += n;
	if(n >= 8U && same_phase((uintptr_t)d, (uintptr_t)s))
	{
		while(((uintptr_t)d & 3U) != 0U)
		{
			*--d = *--s;
			n--;
		}
		word_t *dw = (word_t *)d;
		const word_t *sw = (const word_t *)s;

		while(n >= 4U)
		{
			*--dw = *--sw;
			n -= 4U;
		}
		d = (uint8_t *)dw;
		s = (const uint8_t *)sw;
	}
	while(n != 0U)
	{
		*--d = *--s;
		n--;
	}
}

void *memcpy(void *restrict dst, const void *restrict src, size_t n)
{
	copy_forward(dst, src, n);
	return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	if(d == s || n == 0U)
	{
		return dst;
	}
	if(d < s || d >= s + n)
	{
		copy_forward(d, s, n);
	}
	else
	{
		copy_backward(d, s, n);
	}
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = dst;
	uint8_t b = (uint8_t)c;

	if(n >= 8U)
	{
		while(((uintptr_t)d & 3U) != 0U)
		{
			*d++ = b;
			n--;
		}
		word_t v = (word_t)b * 0x01010101U;
		word_t *dw = (word_t *)d;

		while(n >= 16U)
		{
			dw[0] = v;
			dw[1] = v;
			dw[2] = v;
			dw[3] = v;
			dw += 4;
			n -= 16U;
		}
		while(n >= 4U)
		{
			*dw++ = v;
			n -= 4U;
		}
		d = (uint8_t *)dw;
	}
	while(n != 0U)
	{
		*d++ = b;
		n--;
	}
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *p = a, *q = b;

	if(n >= 8U && same_phase((uintptr_t)p, (uintptr_t)q))
	{
		while(((uintptr_t)p & 3U) != 0U)
		{
			if(*p != *q)
			{
				return (int)*p - (int)*q;
			}
			p++;
			q++;
			n--;
		}
		/* whole equal words skipped; the first differing one is compared a byte at a time */
		while(n >= 4U && *(const word_t *)p == *(const word_t *)q)
		{
			p += 4;
			q += 4;
			n -= 4U;
		}
	}
	while(n != 0U)
	{
		if(*p != *q)
		{
			return (int)*p - (int)*q;
		}
		p++;
		q++;
		n--;
	}
	return 0;
}

/* the ARM EABI names the compiler may call (the library's memcpy.o / memmove.o define them
 * too: defined here, those objects are not pulled in) */
void *__aeabi_memcpy(void *d, const void *s, size_t n) __attribute__((alias("memcpy")));
void *__aeabi_memcpy4(void *d, const void *s, size_t n) __attribute__((alias("memcpy")));
void *__aeabi_memcpy8(void *d, const void *s, size_t n) __attribute__((alias("memcpy")));
void *__aeabi_memmove(void *d, const void *s, size_t n) __attribute__((alias("memmove")));
void *__aeabi_memmove4(void *d, const void *s, size_t n) __attribute__((alias("memmove")));
void *__aeabi_memmove8(void *d, const void *s, size_t n) __attribute__((alias("memmove")));

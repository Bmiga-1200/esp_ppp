/*
 * SPDX-License-Identifier: GPL-3.0-only
 */

/**
 * @file str_util.h
 * @brief Small bounded string helpers shared by C modules.
 */

#ifndef ESP_PPP_STR_UTIL_H
#define ESP_PPP_STR_UTIL_H

#include <stddef.h>
#include <string.h>

/**
 * @brief Copy a NUL-terminated string into a bounded buffer.
 *
 * Copies @p src into @p dst, truncating to fit, and always writes a trailing
 * NUL byte when @p dst is non-NULL and @p dst_size is greater than zero.
 * The call is a no-op when @p dst or @p src is NULL or @p dst_size is zero.
 *
 * @param dst Destination buffer.
 * @param dst_size Capacity of @p dst in bytes, including the terminator.
 * @param src NUL-terminated source string.
 */
static inline void str_util_copy(char *dst, size_t dst_size, const char *src)
{
	size_t len;

	if (dst == NULL || dst_size == 0U || src == NULL) {
		return;
	}

	len = strlen(src);
	if (len >= dst_size) {
		len = dst_size - 1U;
	}

	memcpy(dst, src, len);
	dst[len] = '\0';
}

#endif

/*
 * oslogfmt.h (2026-12-16): turns an os_log call (format + packed arguments, as _os_log_impl gets them) back into text.
 * Packed arguments: 2 bytes (flags, count), then for each argument 1 byte (low 4 bits flags, high 4 bits type: 0 number,
 * 1 count for '*' or '.N', 2 string pointer, 3 data pointer, 4 object), 1 byte size, the value.
 */
#ifndef OSLOGFMT_H
#define OSLOGFMT_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>

struct osl_arg { unsigned type, size; const uint8_t *p; };

static int
osl_next(const uint8_t *buf, uint32_t size, uint32_t *off, struct osl_arg *a)
{
	if (*off + 2 > size)
		return 0;
	a->type = buf[*off] >> 4;
	a->size = buf[*off + 1];
	a->p = buf + *off + 2;
	if (*off + 2 + a->size > size)
		return 0;
	*off += 2 + a->size;
	return 1;
}

static void
osl_text(char *out, size_t n, const char *f, const uint8_t *buf, uint32_t size)
{
	size_t o = 0;
	uint32_t off = 2;
	if (n == 0)
		return;
#define OSL_ROOM (o < n ? n - o : 0)
#define OSL_ADD(...) do { int k_ = snprintf(out + (o < n ? o : n), OSL_ROOM, __VA_ARGS__); if (k_ > 0) o += (size_t)k_; if (o >= n) o = n - 1; } while (0)
	out[0] = 0;
	while (*f && o + 1 < n) {
		if (*f != '%') {
			out[o++] = *f++;
			out[o] = 0;
			continue;
		}
		f++;
		if (*f == '%') {
			out[o++] = *f++;
			out[o] = 0;
			continue;
		}
		if (*f == '{') {                  /* %{public}s */
			while (*f && *f != '}')
				f++;
			if (*f)
				f++;
		}
		char spec[24];
		size_t s = 0;
		spec[s++] = '%';
		struct osl_arg a;
		int prec = -1, isPrec = 0;
		while (*f && strchr("0123456789-+ #.*", *f)) {
			if (*f == '.')
				isPrec = 1;
			if (*f == '*') {
				int v = 0;
				if (!osl_next(buf, size, &off, &a) || a.size != 4)
					return;
				memcpy(&v, a.p, 4);
				if (isPrec)
					prec = v;
				char t[12];
				int k = snprintf(t, sizeof t, "%d", v);
				if (s + (size_t)k < 16) {
					memcpy(spec + s, t, (size_t)k);
					s += (size_t)k;
				}
			} else if (s < 16) {
				spec[s++] = *f;
			}
			f++;
		}
		while (*f && strchr("hlqjztL", *f))
			f++;
		char c = *f;
		if (!c)
			return;
		f++;
		do {
			if (!osl_next(buf, size, &off, &a))
				return;
			if (a.type == 1 && a.size == 4)
				memcpy(&prec, a.p, 4);     /* '.N' written in the format also comes as a count */
		} while (a.type == 1);
		if (strchr("eEfFgGaA", c) && a.size == 8) {
			double v;
			memcpy(&v, a.p, 8);
			spec[s++] = c;
			spec[s] = 0;
			OSL_ADD(spec, v);
		} else if ((c == 's' || c == '@' || c == 'P' || c == 'S') && a.size == 8) {
			const void *v;
			memcpy(&v, a.p, 8);
			if (c == 's' && v) {
				spec[s++] = 's';
				spec[s] = 0;
				OSL_ADD(spec, (const char *)v);
			} else if (c == '@' && v) {
				char t[256] = "?";
				CFStringRef d = CFCopyDescription(v);
				if (d) {
					CFStringGetCString(d, t, sizeof t, kCFStringEncodingUTF8);
					CFRelease(d);
				}
				OSL_ADD("%s", t);
			} else {
				OSL_ADD("%s", v ? "(data)" : "(null)");
			}
		} else if (a.size <= 8) {
			uint64_t v = 0;
			memcpy(&v, a.p, a.size);
			if (c == 'd' || c == 'i' || c == 'D') {
				if (a.size == 4) v = (uint64_t)(int64_t)(int32_t)v;
				if (a.size == 2) v = (uint64_t)(int64_t)(int16_t)v;
				if (a.size == 1) v = (uint64_t)(int64_t)(int8_t)v;
				c = 'd';
			}
			if (c == 'p') {
				OSL_ADD("0x%llx", (unsigned long long)v);
			} else if (c == 'c') {
				OSL_ADD("%c", (int)v);
			} else if (strchr("duxXo", c)) {
				spec[s++] = 'l';
				spec[s++] = 'l';
				spec[s++] = c;
				spec[s] = 0;
				OSL_ADD(spec, (unsigned long long)v);
			} else {
				OSL_ADD("<%%%c 0x%llx>", c, (unsigned long long)v);
			}
		}
		(void)prec;
	}
}
#endif

// SPDX-License-Identifier: AGPL-3.0-or-later
// UTF-8 that is always well formed (ovl35). Names reach the overlay through fixed buffers in the core
// (snprintf into char[64] and the like), and a cut there can fall inside a character: the half
// character then went out in text.bin, chat.bin and lists.bin, and to PS5 notifications. The
// overlay hands its text to Mono's mono_string_new, which refuses ill-formed UTF-8, so the label
// kept whatever it showed before (or nothing): garbage instead of the name.
//
// The rule, everywhere text leaves the core or enters a label:
// - a character cut at the end of a buffer is dropped (never half of one);
// - any other ill-formed byte (a stray continuation byte, a bad lead byte, an overlong form, a
//   surrogate, a code point past U+10FFFF) becomes '?', one '?' per byte, so the result is
//   deterministic, never longer than the input, and ASCII-safe for any font.
// Well-formed text (accents, Greek, Cyrillic, CJK, emoji) passes byte for byte. Pure C, inline:
// the core, the overlay panel (C++) and its worker share it without a link dependency.
#pragma once
#include <stddef.h>

// The length of the well-formed character at s[0..n) (1..4), 0 when s[0] does not start one
// (ill-formed), -1 when it is a well-formed start cut short by n (more bytes would be needed).
static inline int utf8_char_len(const unsigned char *s, size_t n)
{
    if (n == 0)
        return 0;
    const unsigned char c = s[0];
    if (c < 0x80)
        return 1;
    int len;
    unsigned char lo = 0x80, hi = 0xbf; // the allowed range of the second byte
    if (c >= 0xc2 && c <= 0xdf)
        len = 2;
    else if (c >= 0xe0 && c <= 0xef) {
        len = 3;
        if (c == 0xe0)
            lo = 0xa0; // no overlong forms
        else if (c == 0xed)
            hi = 0x9f; // no surrogates
    } else if (c >= 0xf0 && c <= 0xf4) {
        len = 4;
        if (c == 0xf0)
            lo = 0x90;
        else if (c == 0xf4)
            hi = 0x8f; // nothing past U+10FFFF
    } else
        return 0; // a continuation byte, C0/C1 or F5..FF
    for (int i = 1; i < len; i++) {
        if ((size_t)i >= n)
            return -1;
        const unsigned char lim_lo = i == 1 ? lo : 0x80, lim_hi = i == 1 ? hi : 0xbf;
        if (s[i] < lim_lo || s[i] > lim_hi)
            return 0;
    }
    return len;
}

// 1 when s (NUL-terminated) is well-formed UTF-8.
static inline int utf8_valid(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t n = 0;
    while (p[n])
        n++;
    for (size_t i = 0; i < n;) {
        const int len = utf8_char_len(p + i, n - i);
        if (len <= 0)
            return 0;
        i += (size_t)len;
    }
    return 1;
}

// Copies at most max bytes of src (and at most cap-1) into out, by the rule above; control
// characters (below 0x20, and 0x7f) become spaces when spaces is set. Returns the length written.
static inline size_t utf8_copy(char *out, size_t cap, const char *src, size_t max, int spaces)
{
    if (cap == 0)
        return 0;
    const unsigned char *s = (const unsigned char *)(src ? src : "");
    size_t n = 0;
    while (s[n])
        n++;
    if (max > cap - 1)
        max = cap - 1;
    size_t at = 0;
    for (size_t i = 0; i < n && at < max;) {
        const int len = utf8_char_len(s + i, n - i);
        if (len == -1) // a character cut by the end of src: dropped
            break;
        if (len == 0) {
            out[at++] = '?';
            i++;
            continue;
        }
        if (at + (size_t)len > max)
            break; // it does not fit whole: stop before it
        if (len == 1)
            out[at++] = spaces && (s[i] < 0x20 || s[i] == 0x7f) ? ' ' : (char)s[i];
        else
            for (int k = 0; k < len; k++)
                out[at++] = (char)s[i + k];
        i += (size_t)len;
    }
    out[at] = 0;
    return at;
}

// In place: s by the rule above (it can only get shorter).
static inline void utf8_sanitize(char *s)
{
    if (!s)
        return;
    const unsigned char *p = (const unsigned char *)s;
    size_t n = 0, at = 0;
    while (p[n])
        n++;
    for (size_t i = 0; i < n;) {
        const int len = utf8_char_len(p + i, n - i);
        if (len == -1)
            break;
        if (len == 0) {
            s[at++] = '?';
            i++;
            continue;
        }
        for (int k = 0; k < len; k++)
            s[at++] = s[i + k]; // at <= i: never overtakes the reading
        i += (size_t)len;
    }
    s[at] = 0;
}

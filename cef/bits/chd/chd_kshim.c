#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

static void swap_bytes(unsigned char *a, unsigned char *b, size_t size) {
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

/* Iterative heapsort: O(n log n) worst-case, zero recursion, O(1) stack. */
void qsort(void *base, size_t nmemb, size_t size,
           int (*compar)(const void *, const void *)) {
    unsigned char *arr = (unsigned char *)base;
    if (!arr || !compar || size == 0 || nmemb < 2) {
        return;
    }

    for (size_t start = nmemb / 2; start > 0;) {
        start--;
        size_t root = start;
        while (root * 2 + 1 < nmemb) {
            size_t child = root * 2 + 1;
            if (child + 1 < nmemb
                && compar(arr + child * size, arr + (child + 1) * size) < 0) {
                child++;
            }
            if (compar(arr + root * size, arr + child * size) < 0) {
                swap_bytes(arr + root * size, arr + child * size, size);
                root = child;
            } else {
                break;
            }
        }
    }

    for (size_t end = nmemb - 1; end > 0; end--) {
        swap_bytes(arr, arr + end * size, size);
        size_t root = 0;
        while (root * 2 + 1 < end) {
            size_t child = root * 2 + 1;
            if (child + 1 < end
                && compar(arr + child * size, arr + (child + 1) * size) < 0) {
                child++;
            }
            if (compar(arr + root * size, arr + child * size) < 0) {
                swap_bytes(arr + root * size, arr + child * size, size);
                root = child;
            } else {
                break;
            }
        }
    }
}

static int is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* Minimal sscanf supporting whitespace, literals, %d, %u, %i, %x, and %% for libchdr metadata. */
int sscanf(const char *str, const char *fmt, ...) {
    if (!str || !fmt) {
        return -1;
    }

    va_list ap;
    va_start(ap, fmt);
    const char *s = str;
    const char *f = fmt;
    int assigned = 0;

    while (*f) {
        if (is_space(*f)) {
            while (is_space(*f)) {
                f++;
            }
            while (is_space(*s)) {
                s++;
            }
            continue;
        }
        if (*f != '%') {
            if (*s != *f) {
                break;
            }
            s++;
            f++;
            continue;
        }
        f++;
        if (*f == '%') {
            if (*s != '%') {
                break;
            }
            s++;
            f++;
            continue;
        }

        int suppress = 0;
        if (*f == '*') {
            suppress = 1;
            f++;
        }

        char spec = *f++;
        if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X') {
            while (is_space(*s)) {
                s++;
            }
            int neg = 0;
            if (*s == '-' || *s == '+') {
                if (*s == '-') {
                    neg = 1;
                }
                s++;
            }
            int base = (spec == 'x' || spec == 'X') ? 16 : (spec == 'i' ? 0 : 10);
            if (base == 0) {
                if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                    base = 16;
                    s += 2;
                } else if (s[0] == '0') {
                    base = 8;
                } else {
                    base = 10;
                }
            } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                s += 2;
            }

            uint32_t val = 0;
            int digits = 0;
            while (*s) {
                int d = -1;
                if (*s >= '0' && *s <= '9') {
                    d = *s - '0';
                } else if (*s >= 'a' && *s <= 'f') {
                    d = 10 + (*s - 'a');
                } else if (*s >= 'A' && *s <= 'F') {
                    d = 10 + (*s - 'A');
                }
                if (d < 0 || d >= base) {
                    break;
                }
                val = val * (uint32_t)base + (uint32_t)d;
                digits++;
                s++;
            }
            if (!digits) {
                break;
            }

            if (!suppress) {
                if (spec == 'u' || spec == 'x' || spec == 'X') {
                    unsigned int *out = va_arg(ap, unsigned int *);
                    *out = neg ? (unsigned int)(-(int)val) : (unsigned int)val;
                } else {
                    int *out = va_arg(ap, int *);
                    *out = neg ? -(int)val : (int)val;
                }
                assigned++;
            }
        } else {
            break;
        }
    }

    va_end(ap);
    return assigned;
}

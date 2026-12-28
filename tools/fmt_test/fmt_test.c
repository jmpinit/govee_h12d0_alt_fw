/* Compare firmware/fmt.c (built with FMT_PREFIX=fmt_) against the host libc. */
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int fmt_snprintf(char *buf, size_t cap, const char *f, ...);

static int failures, checks;

#define CHECK(...) do { \
    char a[512], b[512]; \
    int na = snprintf(a, sizeof a, __VA_ARGS__); \
    int nb = fmt_snprintf(b, sizeof b, __VA_ARGS__); \
    checks++; \
    if (na != nb || strcmp(a, b)) { \
        if (failures++ < 40) printf("MISMATCH %-12s libc=[%s](%d) fmt=[%s](%d)\n", #__VA_ARGS__, a, na, b, nb); \
    } \
} while (0)

static const char *ffmts[] = {
    "%.7g", "%.14g", "%g", "%e", "%f", "%.0f", "%.3f", "%.1e", "%10.4f", "%-10.2e|", "%+g", "% g",
    "%#g", "%#.0f", "%#.3g", "%G", "%E", "%012.3f", "%.17g", "%.15g", "%.99f", "%a", "%.3a", "%A",
    "%.0e", "%.20e", "%#.0e", "%.0g", "%.1g", "%.2g", "%5.1f|", "%-8g|", "%08.3e", "%.10f", "%.16e",
};

int main(void)
{
    const char *ifmts[] = {"%d", "%5d", "%-5d|", "%05d", "%+d", "% d", "%.3d", "%8.3d", "%x", "%#x", "%#o",
                           "%o", "%X", "%#X", "%u", "%.0d", "%#.0o", "%c", "%%"};
    int ivals[] = {0, 1, -1, 7, 42, -42, 255, 1000, INT_MAX, INT_MIN, 0x7f, 123456};
    for (size_t i = 0; i < sizeof ifmts / sizeof *ifmts; i++)
        for (size_t j = 0; j < sizeof ivals / sizeof *ivals; j++) {
            if (!strcmp(ifmts[i], "%c") && (ivals[j] < 32 || ivals[j] > 126)) continue;
            CHECK(ifmts[i], ivals[j]);
        }
    long long llv[] = {0, 1, -1, LLONG_MAX, LLONG_MIN, 1234567890123LL, -9876543210LL, 1LL << 53};
    const char *llf[] = {"%lld", "%20lld", "%-20lld|", "%llx", "%#llx", "%llu", "%.25lld", "%+lld", "%lli"};
    for (size_t i = 0; i < sizeof llf / sizeof *llf; i++)
        for (size_t j = 0; j < sizeof llv / sizeof *llv; j++)
            CHECK(llf[i], llv[j]);
    CHECK("%hhd %hd %ld %zu %jd %td", 300, 70000, -5L, (size_t)99, (intmax_t)-3, (ptrdiff_t)8);
    CHECK("%s|%10s|%-10s|%.2s|%*s|%-*s|", "abc", "abc", "abc", "abc", 6, "x", 6, "y");
    CHECK("%*d|%-*d|%.*f|%*.*e", 8, 5, 8, 5, 3, 3.14159, 12, 2, 2.5);
    CHECK("%p", (void *)0x1234);
    CHECK("plain text, no conversions");

    double special[] = {0.0, -0.0, 1.0, -1.0, 0.1, 0.5, 1.5, 2.5, 9.5, 99.5, 0.05, 0.15, 0.25, 1e-5, 1e-4,
                        0.0001234, 123456.0, 1234567.0, 12345678.0, 1e15, 1e16, 1e17, 1e21, 1e22, 1e23,
                        1e100, 1e-100, 3.14159265358979, 2.718281828, 9.999999, 0.999999, 0.9999995,
                        99.99999, 999999.5, 0.00000999, 5e-324, DBL_MAX, DBL_MIN, FLT_MAX, FLT_MIN,
                        INFINITY, -INFINITY, NAN, 1.0 / 3, 2.0 / 3, 255.0 / 256, 6.02214076e23,
                        (double)0.1f, (double)3.14159f, (double)1e10f, 1e38, 3.4028234663852886e38};
    for (size_t i = 0; i < sizeof ffmts / sizeof *ffmts; i++)
        for (size_t j = 0; j < sizeof special / sizeof *special; j++) {
            double v = special[j];
            CHECK(ffmts[i], v);
        }

    /* Random values, in the precisions Lua uses for single floats. */
    srand(12345);
    for (int k = 0; k < 20000; k++) {
        double m = (double)rand() / RAND_MAX;
        int e = rand() % 80 - 40;
        double v = (rand() & 1 ? -1 : 1) * m * pow(10, e);
        float fv = (float)v;
        CHECK("%.7g", (double)fv);
        CHECK("%.6g", v);
        CHECK("%.3f", fabs(v) < 1e15 ? v : 1.0);
        CHECK("%.4e", v);
        CHECK("%a", (double)fv);
        CHECK("%.14g", v);
    }
    /* Integers as floats: Lua's "%.7g" followed by ".0" check. */
    for (int k = -2000; k <= 2000; k++) {
        CHECK("%.7g", (double)k);
        CHECK("%.7g", (double)k * 1000.0);
        CHECK("%.7g", k / 8.0);
    }
    /* Truncation and return value. */
    char small[5];
    int n = fmt_snprintf(small, sizeof small, "%d-%s", 123456, "abc");
    checks++;
    if (n != 10 || strcmp(small, "1234")) { failures++; printf("truncation: %d [%s]\n", n, small); }
    n = fmt_snprintf(NULL, 0, "%.3f", 1.5);
    checks++;
    if (n != 5) { failures++; printf("size query: %d\n", n); }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

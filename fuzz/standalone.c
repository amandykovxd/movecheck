/* SPDX-License-Identifier: MIT
 *
 * Driver for the fuzz target without libFuzzer (any compiler):
 *   fuzz_smoke [iterations] [seed]   random inputs biased towards special values
 *   fuzz_smoke file...               replay corpus/crash files
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mc_prng.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static const uint64_t specials[] = {
    0x7ff8000000000000ull, /* NaN */
    0x7ff0000000000000ull, /* +inf */
    0xfff0000000000000ull, /* -inf */
    0x7fefffffffffffffull, /* DBL_MAX */
    0x0000000000000001ull, /* smallest subnormal */
    0x8000000000000000ull, /* -0 */
    0x41cdcd6500000000ull, /* 1e9 */
    0x41cdcd6500000001ull, /* just above 1e9 */
};

static int run_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long n;
    if (!f) {
        perror(path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t *)malloc(n > 0 ? (size_t)n : 1u);
    if (!buf || (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n)) {
        fclose(f);
        free(buf);
        return 1;
    }
    fclose(f);
    LLVMFuzzerTestOneInput(buf, (size_t)n);
    free(buf);
    return 0;
}

int main(int argc, char **argv)
{
    long iters = 20000, i;
    uint64_t seed = 1;
    mc_prng rng;
    static uint8_t buf[4096];

    if (argc > 1 && (argv[1][0] < '0' || argv[1][0] > '9')) {
        int k, rc = 0;
        for (k = 1; k < argc; k++) rc |= run_file(argv[k]);
        printf("replayed %d file(s)\n", argc - 1);
        return rc;
    }
    if (argc > 1) iters = strtol(argv[1], NULL, 10);
    if (argc > 2) seed = (uint64_t)strtoull(argv[2], NULL, 10);
    mc_prng_seed(&rng, seed);
    for (i = 0; i < iters; i++) {
        size_t n = (size_t)(mc_prng_next(&rng) % sizeof buf), j = 0;
        while (j < n) {
            uint64_t x = mc_prng_next(&rng);
            if ((x & 15u) == 0 && j + 8 <= n) {
                uint64_t s = specials[(x >> 4) % (sizeof specials / sizeof specials[0])];
                int b;
                for (b = 7; b >= 0; b--) buf[j++] = (uint8_t)(s >> (8 * b));
            } else if ((x & 15u) < 6) {
                buf[j++] = (uint8_t)((x >> 8) & 0x0c); /* small-delta mode, op 0 */
            } else {
                buf[j++] = (uint8_t)(x >> 8);
            }
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    printf("ran %ld random inputs (seed %llu) without invariant failures\n", iters,
           (unsigned long long)seed);
    return 0;
}

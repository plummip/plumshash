/* test_kw.c — plumkw.h, the static keyword map.
 *
 * A keyword map is small, fixed and hot, so the failure modes that matter
 * are not throughput:
 *
 *   1. keys of every shape a tokenizer meets must be findable. The two
 *      keyword maps this header was written against both fail here — one
 *      rejects every first byte below '_' (all uppercase, all digits), the
 *      other drops keys past its fixed capacity while reporting a full
 *      count. A map that cannot find the keyword "Error" or "7seg" is
 *      worth nothing however fast it probes.
 *   2. an absent key must be absent. 200,000 of them, zero collisions.
 *   3. a full table must say so. Silently dropping the 1025th keyword is
 *      how a tokenizer ends up with a keyword that parses as an
 *      identifier.
 *   4. length is part of the key: "if" and "ifx" are different, an
 *      embedded NUL is data, and a 300-byte identifier is legal.
 *
 * Sections 1-9 are correctness; section 10 times the result so the README
 * numbers are reproducible.
 */
#include "plumkw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int pass = 0, fail = 0;

static void ok(int cond, const char *what) {
    if (cond) { pass++; }
    else { fail++; printf("  FAIL: %s\n", what); }
}

static double ns_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* Every keyword class a scanner will actually ask about. */
static const char *const classes[] = {
    "if", "return", "while", "static", "sizeof",
    "Key1", "Error", "Zebra",           /* uppercase first byte */
    "7seg", "0x1f",                     /* digit first byte */
    "a", "x", "_",                      /* single byte */
    "_priv", "__builtin",               /* leading underscore */
    "C++", "operator", "char8_t",       /* punctuation and long-ish */
    "averylongidentifiername",          /* 23 bytes: past the inline head */
    NULL
};

int main(void) {
    /* 1. every class finds its own id */
    printf("── 1. key classes ──\n");
    {
        plumkw m;
        ok(plumkw_init(&m, 512) == PLUMKW_OK, "init");
        size_t n = 0;
        for (; classes[n]; n++)
            ok(plumkw_add(&m, classes[n], strlen(classes[n]), (uint16_t)(n + 1)) == PLUMKW_OK,
               "add class key");
        int all = 1;
        for (size_t i = 0; i < n; i++) {
            const plumkw_slot *sl = plumkw_get(&m, classes[i], strlen(classes[i]));
            if (!sl || sl->id != (uint16_t)(i + 1)) {
                all = 0;
                printf("  missed: %s\n", classes[i]);
            }
        }
        ok(all, "every class key found with its id");
        ok(m.n == n, "count");
        printf("  %u keys, %zu bytes, capacity %u\n", m.n, plumkw_bytes(&m), m.cap);
        plumkw_free(&m);
    }

    /* 2. absent keys stay absent */
    printf("── 2. absent keys ──\n");
    {
        plumkw m;
        ok(plumkw_init(&m, 512) == PLUMKW_OK, "init");
        for (size_t i = 0; classes[i]; i++)
            plumkw_add(&m, classes[i], strlen(classes[i]), (uint16_t)(i + 1));
        size_t hits = 0;
        char buf[32];
        for (size_t i = 0; i < 200000; i++) {
            int len = snprintf(buf, sizeof buf, "absent_%zu", i);
            if (plumkw_get(&m, buf, (size_t)len)) hits++;
        }
        ok(hits == 0, "200000 absent keys, no false positive");
        /* one byte appended to a real key is a different key */
        hits = 0;
        for (size_t i = 0; classes[i]; i++) {
            size_t L = strlen(classes[i]);
            memcpy(buf, classes[i], L);
            buf[L] = 'x';
            if (plumkw_get(&m, buf, L + 1)) hits++;
        }
        ok(hits == 0, "key + one byte is not found");
        /* length-blind compare would find "if" for "ifx" */
        ok(plumkw_get(&m, "ifx", 3) == NULL, "\"ifx\" is not \"if\"");
        ok(plumkw_get(&m, "i", 1) == NULL, "\"i\" is not \"if\"");
        plumkw_free(&m);
    }

    /* 3. duplicates are refused, not inserted twice */
    printf("── 3. duplicates ──\n");
    {
        plumkw m;
        plumkw_init(&m, 64);
        ok(plumkw_add(&m, "return", 6, 1) == PLUMKW_OK, "add");
        ok(plumkw_add(&m, "return", 6, 2) == PLUMKW_ERR_DUP, "same key, new id refused");
        ok(m.n == 1, "count unchanged");
        ok(plumkw_id(&m, "return", 6) == 1, "original id kept");
        plumkw_free(&m);
    }

    /* 4. a full table says so */
    printf("── 4. capacity ──\n");
    {
        plumkw m;
        ok(plumkw_init(&m, 16) == PLUMKW_OK, "init 16 -> cap 16");
        ok(m.cap == 16, "capacity is the hint rounded up");
        char buf[16];
        int rc = PLUMKW_OK, added = 0, refused = 0;
        for (int i = 0; i < 64; i++) {
            int len = snprintf(buf, sizeof buf, "k%d", i);
            rc = plumkw_add(&m, buf, (size_t)len, (uint16_t)(i + 1));
            if (rc == PLUMKW_OK) added++;
            else if (rc == PLUMKW_ERR_FULL) refused++;
            else break;
        }
        ok(refused > 0, "a full table returns PLUMKW_ERR_FULL");
        ok(rc != PLUMKW_OK || added < 64, "it does not claim to hold 64 keys in 16 slots");
        ok((uint32_t)added == m.n, "count matches the keys actually added");
        size_t found = 0;
        for (int i = 0; i < added; i++) {
            int len = snprintf(buf, sizeof buf, "k%d", i);
            if (plumkw_id(&m, buf, (size_t)len)) found++;
        }
        ok(found == (size_t)added, "every key that was accepted is found");
        printf("  accepted %d, refused %d\n", added, refused);
        plumkw_free(&m);
    }

    /* 5. length is part of the key */
    printf("── 5. lengths ──\n");
    {
        plumkw m;
        plumkw_init(&m, 64);
        char longkey[301];
        memset(longkey, 'q', sizeof longkey - 1);
        longkey[sizeof longkey - 1] = '\0';
        ok(plumkw_add(&m, longkey, 300, 9) == PLUMKW_OK, "300-byte key");
        ok(plumkw_id(&m, longkey, 300) == 9, "300-byte key found");
        ok(plumkw_get(&m, longkey, 299) == NULL, "one byte shorter is a different key");

        char bin[8] = {'a', '\0', 'b', '\0', 'c', 'd', 'e', 'f'};
        ok(plumkw_add(&m, bin, sizeof bin, 10) == PLUMKW_OK, "binary key with NULs");
        ok(plumkw_id(&m, bin, sizeof bin) == 10, "binary key found by length");
        char bin2[8];
        memcpy(bin2, bin, sizeof bin);
        bin2[1] = 'z';
        ok(plumkw_get(&m, bin2, sizeof bin2) == NULL, "NUL position matters");

        ok(plumkw_add(&m, "", 0, 11) == PLUMKW_OK, "empty key is legal");
        ok(plumkw_id(&m, "", 0) == 11, "empty key found");
        ok(plumkw_get(&m, "", 1) == NULL, "one byte is not empty");
        plumkw_free(&m);
    }

    /* 6. id and length ranges */
    printf("── 6. ranges ──\n");
    {
        plumkw m;
        plumkw_init(&m, 32);
        ok(plumkw_add(&m, "x", 1, 0) == PLUMKW_ERR_ID, "id 0 is refused");
        ok(plumkw_add(&m, "x", 1, 65535) == PLUMKW_OK, "id 65535 is accepted");
        ok(plumkw_id(&m, "x", 1) == 65535, "id 65535 round-trips");
        /* len > PLUMKW_MAXLEN is refused before any read of the key */
        ok(plumkw_add(&m, "short", (size_t)PLUMKW_MAXLEN + 1, 1) == PLUMKW_ERR_LEN,
           "len above the packed maximum is refused");
        ok(plumkw_get(&m, "short", (size_t)PLUMKW_MAXLEN + 1) == NULL,
           "lookup of an over-long length returns NULL, not a wild read");
        ok(plumkw_add(NULL, "x", 1, 1) == PLUMKW_ERR_ARG, "NULL map refused");
        ok(plumkw_get(NULL, "x", 1) == NULL, "NULL map lookup");
        plumkw_free(&m);
    }

    /* 7. determinism: same keys, same table bytes */
    printf("── 7. determinism ──\n");
    {
        plumkw a, b;
        plumkw_init(&a, 128);
        plumkw_init(&b, 128);
        for (size_t i = 0; classes[i]; i++) {
            plumkw_add(&a, classes[i], strlen(classes[i]), (uint16_t)(i + 1));
            plumkw_add(&b, classes[i], strlen(classes[i]), (uint16_t)(i + 1));
        }
        ok(a.n == b.n && plumkw_bytes(&a) == plumkw_bytes(&b), "same shape");
        ok(memcmp(a.slot, b.slot, (size_t)a.cap * sizeof *a.slot) == 0, "same slot bytes");
        plumkw_free(&a);
        plumkw_free(&b);
    }

    /* 8. load sweep: the probe budget is never the reason a lookup fails */
    printf("── 8. load ──\n");
    {
        for (uint32_t hint = 16; hint <= 4096; hint *= 2) {
            plumkw m;
            plumkw_init(&m, hint);
            uint32_t want = m.cap / 2; /* fill to a load of 0.5 */
            char buf[24];
            uint32_t added = 0;
            for (uint32_t i = 0; i < want; i++) {
                int len = snprintf(buf, sizeof buf, "kw%u", i);
                if (plumkw_add(&m, buf, (size_t)len, (uint16_t)(i + 1)) != PLUMKW_OK) break;
                added++;
            }
            uint32_t found = 0;
            for (uint32_t i = 0; i < added; i++) {
                int len = snprintf(buf, sizeof buf, "kw%u", i);
                if (plumkw_id(&m, buf, (size_t)len) == (uint16_t)(i + 1)) found++;
            }
            ok(found == added, "all keys found at load 0.5");
            plumkw_free(&m);
        }
    }

    /* 9. timing, for the README */
    printf("── 9. timing ──\n");
    {
        enum { N = 1000 };
        char **k = (char **)malloc(N * sizeof *k);
        size_t *len = (size_t *)malloc(N * sizeof *len);
        for (int i = 0; i < N; i++) {
            k[i] = (char *)malloc(24);
            snprintf(k[i], 24, "kw%d", i);
            len[i] = strlen(k[i]);
        }
        plumkw m;
        plumkw_init(&m, N * 2);
        for (int i = 0; i < N; i++) plumkw_add(&m, k[i], len[i], (uint16_t)(i + 1));

        volatile uint64_t acc = 0;
        double hit = 1e18, miss = 1e18;
        for (int r = 0; r < 7; r++) {
            double t0 = ns_now();
            for (int i = 0; i < N; i++) {
                const plumkw_slot *sl = plumkw_get(&m, k[i], len[i]);
                acc += (uint64_t)(sl ? sl->id : 1);
            }
            double d = (ns_now() - t0) / N;
            if (d < hit) hit = d;
            t0 = ns_now();
            for (int i = 0; i < N; i++) {
                const plumkw_slot *sl = plumkw_get(&m, k[i], len[i] - 1); /* absent */
                acc += (uint64_t)(sl ? sl->id : 1);
            }
            d = (ns_now() - t0) / N;
            if (d < miss) miss = d;
        }
        double scan = 1e18;
        for (int r = 0; r < 7; r++) {
            double t0 = ns_now();
            for (int i = 0; i < N; i++) {
                for (int j = 0; j < N; j++) {
                    if (len[i] == len[j] && memcmp(k[i], k[j], len[i]) == 0) {
                        acc += (uint64_t)j;
                        break;
                    }
                }
            }
            double d = (ns_now() - t0) / N / N; /* per probe, not per lookup */
            if (d < scan) scan = d;
        }
        (void)acc;
        printf("  %d keys: hit %.1f ns  miss %.1f ns  (linear scan costs %.1f ns/probe)\n",
               N, hit, miss, scan);
        ok(hit < 60.0, "hit under 60 ns");
        ok(miss < 60.0, "miss under 60 ns");
        for (int i = 0; i < N; i++) free(k[i]);
        free(k);
        free(len);
        plumkw_free(&m);
    }

    printf("RESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}

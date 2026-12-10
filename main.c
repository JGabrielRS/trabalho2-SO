#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "memory.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

/* ---------- utilidades ------------------------------------------------ */

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static long minor_faults(void)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_minflt;
}

/* xorshift64*: determinístico => as 3 variantes executam EXATAMENTE as
 * mesmas operações e o checksum final deve ser idêntico. */
static inline uint64_t rng_next(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static inline unsigned rnd(uint64_t *s, unsigned n)
{
    return (unsigned)((rng_next(s) >> 32) % n);
}

/* ===================================================================== */
/*  demo                                                                 */
/* ===================================================================== */

static void demo(void)
{
    memory m;
    if (mem_create(&m, 100, 16, PAGES_4K) != 0) { perror("mem_create"); return; }

    printf("== Demo (memoria de 100 bytes) ==\n");
    mem_alloc(&m, 1, 20, ALLOC_FIRST);
    mem_alloc(&m, 2, 10, ALLOC_FIRST);
    mem_alloc(&m, 3, 30, ALLOC_FIRST);
    mem_alloc(&m, 4, 15, ALLOC_FIRST);
    mem_free(&m, 2);
    mem_free(&m, 4);
    printf("apos alloc 1..4 e free 2,4:\n");
    mem_dump(&m, stdout);

    long r = mem_alloc(&m, 5, 8, ALLOC_BEST);
    printf("alloc id=5 sz=8 BEST  -> offset %ld (buraco de 10, nao o de 40)\n", r);
    r = mem_alloc(&m, 6, 8, ALLOC_WORST);
    printf("alloc id=6 sz=8 WORST -> offset %ld (maior buraco)\n", r);
    mem_dump(&m, stdout);

    size_t mv = mem_defrag(&m, DEFRAG_TO_START);
    printf("defrag TO_START moveu %zu bytes:\n", mv);
    mem_dump(&m, stdout);

    mv = mem_defrag(&m, DEFRAG_TO_END);
    printf("defrag TO_END moveu %zu bytes:\n", mv);
    mem_dump(&m, stdout);
    printf("mem_verify -> %d\n", mem_verify(&m));
    mem_destroy(&m);
}

/* ===================================================================== */
/*  teste de correção (aleatório + verificação de invariantes)           */
/* ===================================================================== */

static int self_test(void)
{
    enum { NB = 2000, OPS = 60000 };
    const size_t MEMSZ = 1u << 20;
    memory m;
    size_t live_sz[NB] = {0};
    uint64_t seed = 0x1234567ULL;
    int bad = 0;

    if (mem_create(&m, MEMSZ, NB, PAGES_4K) != 0) { perror("mem_create"); return 1; }

    for (int op = 0; op < OPS && !bad; op++) {
        unsigned c = rnd(&seed, 100);
        int id = (int)rnd(&seed, NB);

        if (c < 45) {
            size_t sz = 1 + rnd(&seed, 2000);
            alloc_mode md = (alloc_mode)rnd(&seed, 4);
            long r = mem_alloc(&m, id, sz, md);
            if (live_sz[id]) { if (r != MEM_ERR_INUSE) { bad = 1; puts("esperava INUSE"); } }
            else if (r >= 0) {
                if ((size_t)r + sz > MEMSZ) { bad = 1; puts("offset invalido"); }
                live_sz[id] = sz;
            } else if (r != MEM_ERR_NOSPACE) { bad = 1; printf("erro inesperado %ld\n", r); }
        } else if (c < 95) {
            int r = mem_free(&m, id);
            if (live_sz[id]) { if (r != 0) { bad = 1; puts("free falhou"); } live_sz[id] = 0; }
            else if (r != MEM_ERR_NOTFOUND) { bad = 1; puts("esperava NOTFOUND"); }
        } else {
            size_t before_used = 0, moved;
            mem_stats_t s0, s1;
            mem_stats(&m, &s0); before_used = s0.used;
            moved = mem_defrag(&m, (defrag_mode)rnd(&seed, 3));
            (void)moved;
            mem_stats(&m, &s1);
            if (s1.used != before_used) { bad = 1; puts("defrag alterou 'used'"); }
            if (s1.n_holes > 1) { bad = 1; puts("defrag deixou mais de 1 buraco"); }
        }

        if (op % 200 == 0 || bad) {
            size_t sum = 0;
            for (int i = 0; i < NB; i++) sum += live_sz[i];
            mem_stats_t s; mem_stats(&m, &s);
            if (s.used != sum) { bad = 1; puts("soma dos tamanhos diverge do modelo"); }
            if (mem_verify(&m)) bad = 1;
        }
    }
    if (!bad && mem_verify(&m)) bad = 1;
    mem_destroy(&m);
    printf("self-test: %s\n", bad ? "FALHOU" : "OK (60000 ops, invariantes e dados integros)");
    return bad;
}

/* ===================================================================== */
/*  benchmark                                                            */
/* ===================================================================== */

#define NPHASE 5
static const char *PHASE[NPHASE] = {
    "criacao + init do pool",
    "preenchimento (NEXT)",
    "churn alloc/free (NEXT)",
    "varreduras BEST/WORST/stats",
    "defrag START/END/OPT"
};

typedef struct {
    double   phase[NPHASE];
    double   total;
    long     faults;
    uint64_t checksum;
    long     alloc_fail;
    long     bytes_moved;
} bench_result;

static int run_workload(page_mode pm, size_t mem_size, int nblocks, bench_result *res)
{
    memset(res, 0, sizeof *res);
    uint8_t *alive = calloc((size_t)nblocks, 1);
    if (!alive) return -1;

    uint64_t seed = 0xC0FFEE1234ULL;
    memory m;
    double t[NPHASE + 1];
    long f0 = minor_faults();

    /* 0) criação */
    t[0] = now_sec();
    if (mem_create(&m, mem_size, nblocks, pm) != 0) { free(alive); return -1; }
    t[1] = now_sec();

    /* 1) preenchimento: NEXT-fit => cada alocação é O(1) amortizado */
    for (int id = 0; id < nblocks; id++) {
        size_t sz = 64 + rnd(&seed, 257);
        if (mem_alloc(&m, id, sz, ALLOC_NEXT) >= 0) alive[id] = 1;
        else res->alloc_fail++;
    }
    t[2] = now_sec();

    /* 2) churn: alterna aleatoriamente alloc/free => lista e nós se embaralham */
    for (long i = 0; i < 2L * nblocks; i++) {
        int id = (int)rnd(&seed, (unsigned)nblocks);
        if (alive[id]) { mem_free(&m, id); alive[id] = 0; }
        else {
            size_t sz = 64 + rnd(&seed, 257);
            if (mem_alloc(&m, id, sz, ALLOC_NEXT) >= 0) alive[id] = 1;
            else res->alloc_fail++;
        }
    }
    t[3] = now_sec();

    /* 3) varreduras completas da lista (BEST/WORST percorrem tudo) */
    unsigned long acc = 0;
    for (int i = 0; i < 100; i++) {
        int id, tries = 0;
        do { id = (int)rnd(&seed, (unsigned)nblocks); } while (alive[id] && ++tries < 1000);
        if (!alive[id]) {
            size_t sz = 64 + rnd(&seed, 257);
            if (mem_alloc(&m, id, sz, (i & 1) ? ALLOC_WORST : ALLOC_BEST) >= 0) alive[id] = 1;
            else res->alloc_fail++;
        }
        tries = 0;
        do { id = (int)rnd(&seed, (unsigned)nblocks); } while (!alive[id] && ++tries < 1000);
        if (alive[id]) { mem_free(&m, id); alive[id] = 0; }
        if (i % 4 == 0) { mem_stats_t st; mem_stats(&m, &st); acc += (unsigned long)st.n_holes; }
    }
    t[4] = now_sec();

    /* 4) defrag: memmove sobre toda a memória simulada + varredura da lista */
    long moved = 0;
    moved += (long)mem_defrag(&m, DEFRAG_TO_START);
    for (int r = 0; r < 3; r++) {
        for (int id = 0; id < nblocks; id++)
            if (alive[id] && rnd(&seed, 100) < 30) { mem_free(&m, id); alive[id] = 0; }
        moved += (long)mem_defrag(&m, r == 0 ? DEFRAG_TO_END
                                  : r == 1 ? DEFRAG_TO_START : DEFRAG_OPT);
    }
    t[5] = now_sec();
    res->faults = minor_faults() - f0;
    res->bytes_moved = moved;

    for (int i = 0; i < NPHASE; i++) res->phase[i] = t[i + 1] - t[i];
    res->total = t[5] - t[0];

    /* checksum + verificação (fora da medição) */
    uint64_t h = 1469598103934665603ULL;
    for (const bloco *n = m.head.next; n != &m.tail; n = n->next) {
        h = (h ^ n->ini) * 1099511628211ULL;
        h = (h ^ n->sz)  * 1099511628211ULL;
        h = (h ^ (uint64_t)n->id) * 1099511628211ULL;
    }
    h = (h ^ acc) * 1099511628211ULL;
    h = (h ^ (uint64_t)moved) * 1099511628211ULL;
    res->checksum = h;
    if (mem_verify(&m)) { fprintf(stderr, "ERRO: mem_verify falhou no benchmark\n"); mem_destroy(&m); free(alive); return -1; }

    mem_destroy(&m);
    free(alive);
    return 0;
}

static int benchmark(size_t mem_mb, int nblocks, int reps)
{
    const size_t mem_size = mem_mb << 20;
    const page_mode modes[3] = { PAGES_4K, PAGES_THP, PAGES_HUGETLB };
    double avg_total[3] = {0}, best_total[3] = {0}, avg_phase[3][NPHASE] = {{0}};
    long   avg_faults[3] = {0};
    uint64_t chk[3] = {0};
    int    ok[3] = {0};

    size_t region_mb = (mem_size + (size_t)nblocks * (sizeof(bloco) + sizeof(bloco *))) >> 20;
    printf("=== Benchmark do Simulador de Alocacao de Memoria ===\n");
    printf("memoria simulada: %zu MB | blocos max: %d | repeticoes: %d | regiao total ~%zu MB\n",
           mem_mb, nblocks, reps, region_mb + 2);
    printf("(HugeTLB precisa de ~%zu paginas de 2MB reservadas em vm.nr_hugepages)\n\n",
           region_mb / 2 + 2);

    for (int k = 0; k < 3; k++) {
        double sum = 0, best = 1e300;
        bench_result r;
        int done = 0;

        for (int rep = 0; rep < reps; rep++) {
            if (run_workload(modes[k], mem_size, nblocks, &r) != 0) {
                if (rep == 0)
                    printf("[%-22s] INDISPONIVEL: %s\n", page_mode_name(modes[k]), strerror(errno));
                break;
            }
            done++;
            sum += r.total;
            if (r.total < best) best = r.total;
            for (int p = 0; p < NPHASE; p++) avg_phase[k][p] += r.phase[p];
            avg_faults[k] += r.faults;
            chk[k] = r.checksum;
            printf("[%-22s] rep %d/%d: %.3f s  (page faults: %ld)\n",
                   page_mode_name(modes[k]), rep + 1, reps, r.total, r.faults);
        }
        if (done == reps) {
            ok[k] = 1;
            avg_total[k] = sum / reps;
            best_total[k] = best;
            avg_faults[k] /= reps;
            for (int p = 0; p < NPHASE; p++) avg_phase[k][p] /= reps;
        } else if (modes[k] == PAGES_HUGETLB && done == 0) {
            printf("  dica: sudo sysctl -w vm.nr_hugepages=%zu   (ver README/instrucoes)\n",
                   region_mb / 2 + 64);
        }
    }

    /* ---- resultados ---- */
    printf("\n=== Resultado (media de %d execucoes) ===\n", reps);
    printf("%-26s %10s %10s %12s\n", "Variante", "media (s)", "melhor (s)", "page faults");
    for (int k = 0; k < 3; k++)
        if (ok[k])
            printf("%-26s %10.3f %10.3f %12ld\n", page_mode_name(modes[k]),
                   avg_total[k], best_total[k], avg_faults[k]);

    printf("\nTempo por fase (media, s):\n%-30s", "fase");
    for (int k = 0; k < 3; k++) if (ok[k]) printf(" %14.14s", page_mode_name(modes[k]));
    putchar('\n');
    for (int p = 0; p < NPHASE; p++) {
        printf("%-30s", PHASE[p]);
        for (int k = 0; k < 3; k++) if (ok[k]) printf(" %14.3f", avg_phase[k][p]);
        putchar('\n');
    }

    if (!ok[0]) { puts("\nVersao normal falhou; nada para comparar."); return 1; }

    printf("\n=== Comparacao com a versao normal (4KB) ===\n");
    for (int k = 1; k < 3; k++) {
        if (!ok[k]) continue;
        double sp = avg_total[0] / avg_total[k];
        double pct = (1.0 - avg_total[k] / avg_total[0]) * 100.0;
        printf("%-26s speedup %.2fx | melhora de %+.1f%% (negativo = mais lento) | checksum %s\n",
               page_mode_name(modes[k]), sp, pct,
               chk[k] == chk[0] ? "identico (OK)" : "DIVERGENTE (!!)");
    }
    return 0;
}

/* ===================================================================== */

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "bench";

    if (!strcmp(cmd, "demo"))  { demo(); return 0; }
    if (!strcmp(cmd, "test"))  return self_test();
    if (!strcmp(cmd, "bench")) {
        size_t mem_mb = argc > 2 ? strtoul(argv[2], NULL, 10) : 256;
        int nblocks   = argc > 3 ? atoi(argv[3]) : 524288;
        int reps      = argc > 4 ? atoi(argv[4]) : 3;
        if (!mem_mb || nblocks <= 0 || reps <= 0) { fprintf(stderr, "parametros invalidos\n"); return 2; }
        return benchmark(mem_mb, nblocks, reps);
    }
    fprintf(stderr, "uso: %s [demo | test | bench [mem_MB] [max_blocos] [repeticoes]]\n", argv[0]);
    return 2;
}

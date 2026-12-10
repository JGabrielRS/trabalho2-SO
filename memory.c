#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "memory.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#endif
#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0x40000
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
#endif

#define ALIGN_UP(x, a) ((((x) + (a) - 1) / (a)) * (a))

/* ===================================================================== */
/*  Região de memória (4KB / THP / HugeTLB)                              */
/* ===================================================================== */

const char *page_mode_name(page_mode mode)
{
    switch (mode) {
    case PAGES_4K:     return "4KB (normal)";
    case PAGES_THP:    return "THP (madvise)";
    case PAGES_HUGETLB:return "HugeTLB (MAP_HUGETLB)";
    }
    return "?";
}

static size_t default_hugepage_size(void)
{
    size_t kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "Hugepagesize: %zu kB", &kb) == 1)
                break;
        fclose(f);
    }
    return kb ? kb * 1024 : 2u * 1024 * 1024;
}

static int region_create(region *r, size_t len, page_mode mode)
{
    const int prot = PROT_READ | PROT_WRITE;
    const int base_flags = MAP_PRIVATE | MAP_ANONYMOUS;
    void *p;

    memset(r, 0, sizeof *r);
    r->mode = mode;

    switch (mode) {
    case PAGES_4K: {
        size_t ps = (size_t)sysconf(_SC_PAGESIZE);
        len = ALIGN_UP(len, ps);
        p = mmap(NULL, len, prot, base_flags, -1, 0);
        if (p == MAP_FAILED) return -1;
        /* Garante que este é o caso "normal": sem THP silencioso. */
        madvise(p, len, MADV_NOHUGEPAGE);
        r->base = r->ptr = p;
        r->map_len = r->len = len;
        r->page_sz = ps;
        return 0;
    }
    case PAGES_THP: {
        size_t hp = default_hugepage_size();
        len = ALIGN_UP(len, hp);
        size_t ml = len + hp;               /* folga para alinhar em 2MB */
        p = mmap(NULL, ml, prot, base_flags, -1, 0);
        if (p == MAP_FAILED) return -1;
        void *a = (void *)ALIGN_UP((uintptr_t)p, hp);
        if (madvise(a, len, MADV_HUGEPAGE) != 0) {
            int e = errno; munmap(p, ml); errno = e;
            return -1;
        }
        r->base = p; r->map_len = ml;
        r->ptr = a;  r->len = len;
        r->page_sz = hp;
        return 0;
    }
    case PAGES_HUGETLB: {
        size_t hp = default_hugepage_size();
        len = ALIGN_UP(len, hp);
        p = mmap(NULL, len, prot, base_flags | MAP_HUGETLB, -1, 0);
        if (p == MAP_FAILED) return -1;   /* ENOMEM: pool vazio/insuficiente */
        r->base = r->ptr = p;
        r->map_len = r->len = len;
        r->page_sz = hp;
        return 0;
    }
    }
    errno = EINVAL;
    return -1;
}

static void region_destroy(region *r)
{
    if (r->base) munmap(r->base, r->map_len);
    memset(r, 0, sizeof *r);
}

/* ===================================================================== */
/*  Criação / destruição                                                 */
/* ===================================================================== */

int mem_create(memory *m, size_t mem_size, int max_blocks, page_mode mode)
{
    memset(m, 0, sizeof *m);
    if (mem_size == 0 || max_blocks <= 0) { errno = EINVAL; return -1; }

    /* Layout da região única:  [pool de nós][tabela id->nó][memória simulada]
     * Tudo na mesma região => tudo se beneficia das huge pages. */
    size_t pool_bytes = (size_t)max_blocks * sizeof(bloco);
    size_t off_ids    = ALIGN_UP(pool_bytes, 64);
    size_t ids_bytes  = (size_t)max_blocks * sizeof(bloco *);
    size_t off_mem    = ALIGN_UP(off_ids + ids_bytes, 4096);
    size_t total      = off_mem + mem_size;

    if (region_create(&m->reg, total, mode) != 0) return -1;

    char *b = (char *)m->reg.ptr;      /* mmap devolve memória zerada */
    m->pool       = (bloco *)b;
    m->by_id      = (bloco **)(b + off_ids);
    m->mem        = (uint8_t *)(b + off_mem);
    m->mem_size   = mem_size;
    m->max_blocks = max_blocks;

    for (int i = 0; i < max_blocks - 1; i++) m->pool[i].next = &m->pool[i + 1];
    m->pool[max_blocks - 1].next = NULL;
    m->free_nodes = &m->pool[0];

    m->head.id = m->tail.id = -1;
    m->head.ini = 0;        m->head.sz = 0;
    m->tail.ini = mem_size; m->tail.sz = 0;
    m->head.prev = NULL;    m->head.next = &m->tail;
    m->tail.prev = &m->head;m->tail.next = NULL;
    m->rover = &m->head;
    m->n_blocks = 0;
    return 0;
}

void mem_destroy(memory *m)
{
    region_destroy(&m->reg);
    memset(m, 0, sizeof *m);
}

/* ===================================================================== */
/*  Alocação                                                             */
/* ===================================================================== */

/* Buraco logo após o nó 'a' (entre a e a->next). */
static inline size_t gap_after(const bloco *a)
{
    return a->next->ini - (a->ini + a->sz);
}

static inline uint8_t stamp(int id) { return (uint8_t)((unsigned)id * 31u + 7u); }

/* Devolve o nó APÓS o qual o novo bloco será inserido (ou NULL). */
static bloco *find_gap(memory *m, size_t sz, alloc_mode mode)
{
    bloco *a, *best = NULL;
    size_t best_gap = 0, g;

    switch (mode) {
    case ALLOC_FIRST:
        for (a = &m->head; a != &m->tail; a = a->next)
            if (gap_after(a) >= sz) return a;
        return NULL;

    case ALLOC_BEST:
        for (a = &m->head; a != &m->tail; a = a->next) {
            g = gap_after(a);
            if (g >= sz && (best == NULL || g < best_gap)) {
                best = a; best_gap = g;
                if (g == sz) break;           /* encaixe perfeito */
            }
        }
        return best;

    case ALLOC_WORST:
        for (a = &m->head; a != &m->tail; a = a->next) {
            g = gap_after(a);
            if (g >= sz && (best == NULL || g > best_gap)) {
                best = a; best_gap = g;
            }
        }
        return best;

    case ALLOC_NEXT: {
        bloco *start = m->rover;
        for (a = start; a != &m->tail; a = a->next)       /* rover -> fim  */
            if (gap_after(a) >= sz) return a;
        for (a = &m->head; a != start; a = a->next)       /* início -> rover */
            if (gap_after(a) >= sz) return a;
        return NULL;
    }
    }
    return NULL;
}

long mem_alloc(memory *m, int id, size_t sz, alloc_mode mode)
{
    if (id < 0 || id >= m->max_blocks || sz == 0) return MEM_ERR_BADARG;
    if (m->by_id[id] != NULL) return MEM_ERR_INUSE;

    bloco *a = find_gap(m, sz, mode);
    if (!a) return MEM_ERR_NOSPACE;

    bloco *n = m->free_nodes;           /* nunca é NULL: #nós == #ids */
    m->free_nodes = n->next;

    n->id  = id;
    n->sz  = sz;
    n->ini = a->ini + a->sz;
    n->prev = a;
    n->next = a->next;
    a->next->prev = n;
    a->next = n;

    m->by_id[id] = n;
    m->rover = n;
    m->n_blocks++;

    /* Carimbo no 1º e no último byte: usado por mem_verify para provar
     * que o defrag moveu os dados corretamente (e toca a memória). */
    m->mem[n->ini] = stamp(id);
    m->mem[n->ini + sz - 1] = stamp(id);
    return (long)n->ini;
}

int mem_free(memory *m, int id)
{
    if (id < 0 || id >= m->max_blocks) return MEM_ERR_BADARG;
    bloco *n = m->by_id[id];
    if (!n) return MEM_ERR_NOTFOUND;

    if (m->rover == n) m->rover = n->prev;   /* prev nunca é NULL (há head) */
    n->prev->next = n->next;
    n->next->prev = n->prev;

    n->next = m->free_nodes;                 /* devolve ao pool (LIFO) */
    m->free_nodes = n;
    m->by_id[id] = NULL;
    m->n_blocks--;
    return 0;
}

/* ===================================================================== */
/*  Desfragmentação                                                      */
/* ===================================================================== */

static size_t defrag_cost(const memory *m, int to_start)
{
    size_t cost = 0;
    if (to_start) {
        size_t cur = 0;
        for (const bloco *n = m->head.next; n != &m->tail; n = n->next) {
            if (n->ini != cur) cost += n->sz;
            cur += n->sz;
        }
    } else {
        size_t cur = m->mem_size;
        for (const bloco *n = m->tail.prev; n != &m->head; n = n->prev) {
            cur -= n->sz;
            if (n->ini != cur) cost += n->sz;
        }
    }
    return cost;
}

size_t mem_defrag(memory *m, defrag_mode mode)
{
    size_t moved = 0;

    if (mode == DEFRAG_OPT)
        mode = (defrag_cost(m, 1) <= defrag_cost(m, 0)) ? DEFRAG_TO_START
                                                        : DEFRAG_TO_END;
    switch (mode) {
    case DEFRAG_TO_START: {
        size_t cur = 0;
        for (bloco *n = m->head.next; n != &m->tail; n = n->next) {
            if (n->ini != cur) {             /* cur < ini: memmove cobre overlap */
                memmove(m->mem + cur, m->mem + n->ini, n->sz);
                n->ini = cur;
                moved += n->sz;
            }
            cur += n->sz;
        }
        break;
    }
    case DEFRAG_TO_END: {
        size_t cur = m->mem_size;
        for (bloco *n = m->tail.prev; n != &m->head; n = n->prev) {
            cur -= n->sz;
            if (n->ini != cur) {             /* cur > ini */
                memmove(m->mem + cur, m->mem + n->ini, n->sz);
                n->ini = cur;
                moved += n->sz;
            }
        }
        break;
    }
    default:
        break;
    }
    return moved;
}

/* ===================================================================== */
/*  Estatísticas, dump e verificação                                     */
/* ===================================================================== */

void mem_stats(const memory *m, mem_stats_t *st)
{
    memset(st, 0, sizeof *st);
    for (const bloco *a = &m->head; a != &m->tail; a = a->next) {
        size_t g = gap_after(a);
        if (g) {
            st->n_holes++;
            st->free_total += g;
            if (g > st->largest_hole) st->largest_hole = g;
        }
        if (a != &m->head) { st->used += a->sz; st->n_blocks++; }
    }
    st->ext_frag = st->free_total
        ? 1.0 - (double)st->largest_hole / (double)st->free_total : 0.0;
}

void mem_dump(const memory *m, FILE *out)
{
    fprintf(out, "  memoria: %zu bytes | blocos: %d\n", m->mem_size, m->n_blocks);
    size_t pos = 0;
    for (const bloco *n = m->head.next; n != &m->tail; n = n->next) {
        if (n->ini > pos)
            fprintf(out, "    [%6zu .. %6zu)  LIVRE  (%zu)\n", pos, n->ini, n->ini - pos);
        fprintf(out, "    [%6zu .. %6zu)  id=%-4d (%zu)\n", n->ini, n->ini + n->sz, n->id, n->sz);
        pos = n->ini + n->sz;
    }
    if (pos < m->mem_size)
        fprintf(out, "    [%6zu .. %6zu)  LIVRE  (%zu)\n", pos, m->mem_size, m->mem_size - pos);
}

#define FAIL(...) do { fprintf(stderr, "mem_verify: " __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)

int mem_verify(const memory *m)
{
    size_t end = 0;
    int count = 0;
    const bloco *prev = &m->head;

    for (const bloco *n = m->head.next; n != &m->tail; prev = n, n = n->next) {
        if (n->prev != prev)            FAIL("prev quebrado no id %d", n->id);
        if (n->sz == 0)                 FAIL("bloco vazio id %d", n->id);
        if (n->ini < end)               FAIL("sobreposicao/desordem no id %d", n->id);
        if (n->ini + n->sz > m->mem_size) FAIL("bloco id %d passa do fim", n->id);
        if (n->id < 0 || n->id >= m->max_blocks || m->by_id[n->id] != n)
                                        FAIL("by_id inconsistente no id %d", n->id);
        if (m->mem[n->ini] != stamp(n->id) || m->mem[n->ini + n->sz - 1] != stamp(n->id))
                                        FAIL("dados corrompidos no id %d", n->id);
        end = n->ini + n->sz;
        if (++count > m->max_blocks)    FAIL("ciclo na lista");
    }
    if (m->tail.prev != prev)           FAIL("tail.prev quebrado");
    if (count != m->n_blocks)           FAIL("n_blocks=%d mas lista tem %d", m->n_blocks, count);
    return 0;
}

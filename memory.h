#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ---------- Enumerações ---------------------------------------------- */

typedef enum {
    ALLOC_FIRST,   /* primeiro buraco que couber                          */
    ALLOC_BEST,    /* menor buraco que couber                             */
    ALLOC_WORST,   /* maior buraco                                        */
    ALLOC_NEXT     /* igual ao FIRST, mas começa onde a última alocação parou */
} alloc_mode;

/* Nomes explícitos: o sentido da compactação não depende de interpretação. */
typedef enum {
    DEFRAG_TO_START, /* empurra todos os blocos para o início (livre no fim) */
    DEFRAG_TO_END,   /* empurra todos os blocos para o fim (livre no início) */
    DEFRAG_OPT       /* escolhe o sentido que move MENOS bytes                */
} defrag_mode;

/* Como a região de memória do simulador é obtida do SO. */
typedef enum {
    PAGES_4K,        /* páginas normais de 4KB (THP desligado via madvise)  */
    PAGES_THP,       /* Transparent Huge Pages (madvise MADV_HUGEPAGE)      */
    PAGES_HUGETLB    /* Huge Pages explícitas (mmap MAP_HUGETLB)            */
} page_mode;

/* ---------- Códigos de erro ------------------------------------------ */
#define MEM_ERR_NOSPACE  (-1)  /* nenhum buraco comporta o bloco   */
#define MEM_ERR_BADARG   (-2)  /* id fora do intervalo ou sz == 0  */
#define MEM_ERR_INUSE    (-3)  /* id já está alocado               */
#define MEM_ERR_NOTFOUND (-4)  /* id não está alocado (no free)    */

/* ---------- Estruturas ----------------------------------------------- */

/* Nó da lista duplamente encadeada, ordenada por 'ini'.
 * Todos os nós vêm de um pool contíguo dentro da região mmap'ada. */
typedef struct bloco {
    struct bloco *prev, *next;
    size_t ini;   /* offset de início na memória simulada */
    size_t sz;    /* tamanho do bloco                      */
    int    id;
} bloco;

typedef struct {
    void  *base;      /* retorno do mmap (para munmap)            */
    size_t map_len;   /* tamanho mapeado (para munmap)            */
    void  *ptr;       /* início utilizável (alinhado)             */
    size_t len;       /* tamanho utilizável                       */
    size_t page_sz;   /* tamanho de página efetivo                */
    page_mode mode;
} region;

typedef struct {
    region   reg;
    uint8_t *mem;        /* a "memória" simulada (mem_size bytes)        */
    size_t   mem_size;
    bloco   *pool;       /* pool de nós (max_blocks)                     */
    bloco  **by_id;      /* id -> nó, para free em O(1)                  */
    int      max_blocks; /* ids válidos: [0, max_blocks)                 */
    bloco   *free_nodes; /* lista livre de nós do pool                   */
    bloco    head, tail; /* sentinelas (head.ini=0, tail.ini=mem_size)   */
    bloco   *rover;      /* última alocação (para NEXT)                  */
    int      n_blocks;
} memory;   /* NÃO mover/copiar depois de mem_create (sentinelas internas) */

typedef struct {
    size_t used, free_total, largest_hole;
    int    n_blocks, n_holes;
    double ext_frag;     /* 1 - maior_buraco/livre_total */
} mem_stats_t;

/* ---------- API ------------------------------------------------------- */

/* Retorna 0 em sucesso; -1 em erro (errno preenchido). */
int    mem_create(memory *m, size_t mem_size, int max_blocks, page_mode mode);
void   mem_destroy(memory *m);

/* Retorna o offset do bloco (>= 0) ou um MEM_ERR_* (< 0). */
long   mem_alloc(memory *m, int id, size_t sz, alloc_mode mode);
int    mem_free(memory *m, int id);

/* Retorna quantos bytes foram movidos (memmove). */
size_t mem_defrag(memory *m, defrag_mode mode);

void   mem_stats(const memory *m, mem_stats_t *st);
void   mem_dump(const memory *m, FILE *out);

/* Valida invariantes da lista e a integridade dos dados (carimbos).
 * Retorna 0 se tudo OK; > 0 (e mensagem em stderr) se houver problema. */
int    mem_verify(const memory *m);

const char *page_mode_name(page_mode mode);

#endif

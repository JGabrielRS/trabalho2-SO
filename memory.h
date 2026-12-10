#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Enumerators

typedef enum {
    ALLOC_FIRST,   
    ALLOC_BEST,    
    ALLOC_WORST,   
    ALLOC_NEXT     
} alloc_mode;

typedef enum {
    DEFRAG_TO_START, 
    DEFRAG_TO_END,   
    DEFRAG_OPT  // move menor quantidade de bytes entre os dois
} defrag_mode;

typedef enum {
    PAGES_4K,        
    PAGES_THP,       
    PAGES_HUGETLB    
} page_mode;

// Errors

#define MEM_ERR_NOSPACE  (-1)  
#define MEM_ERR_BADARG   (-2)  
#define MEM_ERR_INUSE    (-3)  
#define MEM_ERR_NOTFOUND (-4)  

// Structs

typedef struct bloco {
    struct bloco *prev, *next;
    size_t ini;   
    size_t sz;    
    int    id;
} bloco;

typedef struct {
    void  *base;   
    size_t map_len;   
    void  *ptr;       
    size_t len;      
    size_t page_sz;  
    page_mode mode;
} region;

// NÃO mover/copiar depois de mem_create (sentinelas internas) 
typedef struct {
    region   reg;
    uint8_t *mem;       
    size_t   mem_size;
    bloco   *pool;       
    bloco  **by_id;      
    int      max_blocks; 
    bloco   *free_nodes; 
    bloco    head, tail; 
    bloco   *rover;      
    int      n_blocks;
} memory;  

typedef struct {
    size_t used, free_total, largest_hole;
    int    n_blocks, n_holes;
    double ext_frag;     // 1 - maior_buraco/livre_total
} mem_stats_t;

// Functions

// Retorna 0 em sucesso; -1 em erro (errno preenchido). 
int    mem_create(memory *m, size_t mem_size, int max_blocks, page_mode mode);
void   mem_destroy(memory *m);

// Retorna o offset do bloco (>= 0) ou um MEM_ERR_* (< 0).
long   mem_alloc(memory *m, int id, size_t sz, alloc_mode mode);
int    mem_free(memory *m, int id);

// Retorna quantos bytes foram movidos (memmove).
size_t mem_defrag(memory *m, defrag_mode mode);

void   mem_stats(const memory *m, mem_stats_t *st);
void   mem_dump(const memory *m, FILE *out);

// Retorna 0 se tudo OK; > 0 (e mensagem em stderr) se houver problema.
int    mem_verify(const memory *m);

const char *page_mode_name(page_mode mode);

#endif

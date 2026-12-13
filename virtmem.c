#include "virtmem_types.h"
#include "virtmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "queue.h"

const char* eviction_algo_str[] = { "FIFO", "RANDOM", "LRU", "NRU", "CLOCK", NULL };

static eviction_algo_en eviction_algo = FIFO;

static int npageacc = 0;
static int npagefaults = 0;
static int nswapin = 0;
static int nswapout = 0;

// Read-Write Lock para sincronizar o acesso concorrente à memória virtual e estatísticas
static pthread_rwlock_t vm_rwlock = PTHREAD_RWLOCK_INITIALIZER;

int set_eviction_algo(const char *ev_str) {
    for (int i = 0; eviction_algo_str[i] != NULL; i++) {
        if (strcasecmp(eviction_algo_str[i], ev_str) == 0) {
            eviction_algo = (eviction_algo_en) i;
            return eviction_algo;
        }
    }
    return -1;
}

const char *get_eviction_algo_str(void) {
    return eviction_algo_str[eviction_algo];
}

/* ------------------------------------------------------------------ */
/* Criação de estruturas                                              */
/* ------------------------------------------------------------------ */

frame_table_t *create_frame_table(int num_pframes) {
    if (num_pframes <= 0) {
        printf("create_frame_table: invalid num_pframes=%d\n", num_pframes);
        return NULL;
    }

    frame_table_t *ft = malloc(sizeof(frame_table_t));
    if (!ft) {
        printf("Cannot allocate memory for frame table\n");
        return NULL;
    }

    ft->frames = calloc((size_t)num_pframes, sizeof(frame_desc_t));
    if (!ft->frames) {
        printf("Cannot allocate memory for frame descriptors\n");
        free(ft);
        return NULL;
    }
    ft->num_pframes = num_pframes;

    if (init_free_stack(&ft->free_stack, num_pframes) < 0) {
        free(ft->frames);
        free(ft);
        return NULL;
    }
    if (init_eviction_arr(&ft->eviction_order, num_pframes) < 0) {
        printf("Cannot allocate memory for eviction order\n");
        free(ft->free_stack.ids);
        free(ft->frames);
        free(ft);
        return NULL;
    }
    return ft;
}

int create_page_table(page_table_t *pt, int num_vpages) {
    if (pt == NULL || num_vpages <= 0) {
        printf("Invalid page table\n");
        return -1;
    }
    pt->ptes = malloc((size_t)num_vpages * sizeof(pte_t));
    if (pt->ptes == NULL) {
        printf("Cannot allocate memory for page table\n");
        return -1;
    }
    pt->nvalid = num_vpages;
    for (int i = 0; i < num_vpages; ++i) {
        pt->ptes[i].pfn = INVALID_PFN;
        pt->ptes[i].present = 0;
        pt->ptes[i].referenced = 0;
        pt->ptes[i].dirty = 0;
        pt->ptes[i].last_accessed = 0;
    }
    return 0;
}

int is_active(pte_t *page) {
    return page != NULL && page->present;
}

int is_valid(pte_t *page) {
    return page != NULL && page->pfn != INVALID_PFN;
}

pte_t *find_page(page_table_t *pt, int32_t vpn) {
    if (pt == NULL || vpn < 0 || (uint32_t)vpn >= pt->nvalid) {
        return NULL;
    }
    return &pt->ptes[vpn];
}

/* ------------------------------------------------------------------ */
/* Pilha de frames livres                                            */
/* ------------------------------------------------------------------ */

int init_free_stack(free_stack_t *stack, int num_pframes) {
    if (stack == NULL || num_pframes <= 0) {
        printf("Invalid free stack\n");
        return -1;
    }
    stack->ids = malloc((size_t)num_pframes * sizeof(uint32_t));
    if (stack->ids == NULL) {
        printf("Cannot allocate memory for free stack\n");
        return -1;
    }
    stack->top = num_pframes - 1;
    stack->max_size = num_pframes;
    for (int i = 0; i < num_pframes; ++i) stack->ids[i] = i;
    return 0;
}

int push_free_frame(free_stack_t *stack, int pfn) {
    if (stack == NULL || pfn < 0 || stack->top >= (stack->max_size - 1)) {
        return 0;
    }
    stack->ids[++(stack->top)] = (uint32_t)pfn;
    return 1;
}

int pop_free_frame(free_stack_t *stack) {
    if (stack == NULL || stack->top < 0) return INVALID_PFN;
    int pfn = stack->ids[0];
    for (int i = 1; i <= stack->top; ++i) stack->ids[i - 1] = stack->ids[i];
    stack->top--;
    return pfn;
}

/* ------------------------------------------------------------------ */
/* Swap (backing store)                                              */
/* ------------------------------------------------------------------ */

int swap_out(swap_hash_t *swap, frame_desc_t *fd) {
    pte_t *pte = fd->pte;
    uint64_t page_key = (((uint64_t)fd->pid) << 32) | ((uint64_t)fd->vpn);

    swapped_page_t *existing = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), existing);
    if (existing) {
        existing->dirty = pte->dirty;
        existing->last_accessed = pte->last_accessed;
        nswapout++;
        return 0;
    }

    swapped_page_t *swapped_page = malloc(sizeof(swapped_page_t));
    if (!swapped_page) {
        printf("Cannot allocate memory for swapped page\n");
        return -1;
    }
    swapped_page->page_id = page_key;
    swapped_page->dirty = pte->dirty;
    swapped_page->last_accessed = pte->last_accessed;
    HASH_ADD(hh, swap->pages, page_id, sizeof(uint64_t), swapped_page);
    swap->num_swapped += 1;
    nswapout++;
    return 0;
}

void destroy_swap(swap_hash_t *swap) {
    if (swap == NULL) return;
    pthread_rwlock_wrlock(&vm_rwlock);
    swapped_page_t *swapped_page, *tmp;
    HASH_ITER(hh, swap->pages, swapped_page, tmp) {
        HASH_DEL(swap->pages, swapped_page);
        free(swapped_page);
    }
    swap->num_swapped = 0;
    pthread_rwlock_unlock(&vm_rwlock);
}

int swap_in(swap_hash_t *swap, frame_desc_t *fd) {
    pte_t *pte = fd->pte;
    uint64_t page_key = (((uint64_t)fd->pid) << 32) | ((uint64_t)fd->vpn);
    swapped_page_t *swapped_page = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), swapped_page);
    if (!swapped_page) {
        printf("vpn %d of process %d not found in swap\n", fd->vpn, fd->pid);
        return -1;
    }
    pte->dirty = 0;
    pte->last_accessed = swapped_page->last_accessed;
    nswapin++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Pedido e evicção de páginas                                       */
/* ------------------------------------------------------------------ */

pte_t *page_request(pcb_t *pcb, frame_table_t *frame_table, swap_hash_t *swap, int vpn, int is_write, int core_id) {
    uint32_t current_time_ms = now_ms();
    npageacc++;

    pte_t *pte = find_page(&pcb->page_table, vpn);
    if (pte == NULL) {
        printf("[CORE %d][VM %s] ERROR: invalid VPN %d for PID=%d\n",
               core_id, get_eviction_algo_str(), vpn, pcb->pid);
        return NULL;
    }

    if (is_active(pte)) { // Page Hit
        update_eviction_array(&frame_table->eviction_order, pte->pfn, current_time_ms);
        printf("[CORE %d][VM %s] HIT: PID=%d VPN=%d (%s) -> already in PFN=%d (free_frames=%d)\n",
               core_id, get_eviction_algo_str(), pcb->pid, vpn, is_write ? "WRITE" : "READ",
               pte->pfn, frame_table->free_stack.top + 1);
        return pte;
    }

    npagefaults++;

    if (is_valid(pte)) { // Page Fault - Está em Swap
        int32_t next_pfn = pop_free_frame(&frame_table->free_stack);
        if (next_pfn == INVALID_PFN) {
            printf("[CORE %d][VM %s] ERROR: no free pframe to swap in VPN=%d of PID=%d\n",
                   core_id, get_eviction_algo_str(), vpn, pcb->pid);
            return NULL;
        }
        frame_desc_t *fd = &frame_table->frames[next_pfn];
        fd->pte = pte;
        fd->pid = pcb->pid;
        fd->vpn = vpn;
        if (swap_in(swap, fd) < 0) {
            printf("[CORE %d][VM %s] WARNING: swap-in failed for VPN=%d of PID=%d\n",
                   core_id, get_eviction_algo_str(), vpn, pcb->pid);
        }
        pte->pfn = next_pfn;
        update_eviction_array(&frame_table->eviction_order, next_pfn, current_time_ms);
        printf("[CORE %d][VM %s] FAULT (SWAP-IN): PID=%d VPN=%d (%s) -> PFN=%d (free_frames=%d)\n",
               core_id, get_eviction_algo_str(), pcb->pid, vpn, is_write ? "WRITE" : "READ",
               next_pfn, frame_table->free_stack.top + 1);
        return pte;
    }

    // Page Fault - Página nunca alocada -> alocar frame livre
    int32_t next_pfn = pop_free_frame(&frame_table->free_stack);
    if (next_pfn == INVALID_PFN) {
        printf("[CORE %d][VM %s] ERROR: no free pframe to allocate VPN=%d of PID=%d\n",
               core_id, get_eviction_algo_str(), vpn, pcb->pid);
        return NULL;
    }
    frame_desc_t *fd = &frame_table->frames[next_pfn];
    pte->pfn = next_pfn;
    fd->pte = pte;
    fd->pid = pcb->pid;
    fd->vpn = vpn;
    fd->pte->dirty = 1; // páginas novas nascem "dirty"
    update_eviction_array(&frame_table->eviction_order, next_pfn, current_time_ms);
    printf("[CORE %d][VM %s] FAULT (ALLOC): PID=%d VPN=%d (%s) -> PFN=%d (free_frames=%d)\n",
           core_id, get_eviction_algo_str(), pcb->pid, vpn, is_write ? "WRITE" : "READ",
           next_pfn, frame_table->free_stack.top + 1);
    return pte;
}

int page_eviction(frame_table_t *frame_table, swap_hash_t *swap, int32_t min_pages_threshold, int core_id) {
    while (frame_table->free_stack.top + 1 < min_pages_threshold) {
        int evict_pfn = evict(&frame_table->eviction_order);
        if (evict_pfn == INVALID_PFN) {
            printf("[CORE %d][VM %s] No pframe to evict!\n", core_id, get_eviction_algo_str());
            return -1;
        }
        frame_desc_t *fd = &frame_table->frames[evict_pfn];
        pte_t *pte = fd->pte;
        if (!pte) {
            printf("[CORE %d][VM %s] pfn %d has no valid vpn to evict!\n",
                   core_id, get_eviction_algo_str(), evict_pfn);
            continue;
        }

        int was_dirty = pte->dirty;
        int32_t victim_pid = fd->pid;
        uint32_t victim_vpn = fd->vpn;

        pte->present = 0;
        if (was_dirty) {
            if (swap_out(swap, fd) < 0) {
                printf("[CORE %d][VM %s] Failed to swap out VPN=%u of PID=%d\n",
                       core_id, get_eviction_algo_str(), victim_vpn, victim_pid);
            }
        }

        fd->pte = NULL;
        fd->pid = -1;
        fd->vpn = 0;

        push_free_frame(&frame_table->free_stack, evict_pfn);

        printf("[CORE %d][VM %s] EVICT: Victim PFN=%d (PID=%d, VPN=%u, dirty=%d) -> %s (free_frames=%d)\n",
               core_id, get_eviction_algo_str(), evict_pfn, victim_pid, victim_vpn,
               was_dirty, was_dirty ? "SWAP-OUT" : "DISCARDED",
               frame_table->free_stack.top + 1);
    }
    return 0;
}

void handle_pages_mt(int core_id, pcb_t *task, frame_table_t *frame_table, swap_hash_t *swap, int threshold) {
    if (!task || task->requested_pages.count == 0) return;

    pthread_rwlock_wrlock(&vm_rwlock);
    for (uint32_t i = 0; i < task->requested_pages.count; i++) {
        int vpn = task->requested_pages.ids[i];
        int is_write = 0;
        if (vpn < 0) {
            is_write = 1;
            vpn = -vpn;
        }

        pte_t *check = find_page(&task->page_table, vpn);
        if (!is_active(check)) {
            page_eviction(frame_table, swap, threshold, core_id);
        }

        pte_t *pte = page_request(task, frame_table, swap, vpn, is_write, core_id);
        if (!pte) continue;
        pte->present = 1;
        pte->referenced = 1;
        pte->last_accessed = now_ms();
        if (is_write) pte->dirty = 1;
    }
    pthread_rwlock_unlock(&vm_rwlock);
}

/* ------------------------------------------------------------------ */
/* Libertação de páginas quando o processo termina                   */
/* ------------------------------------------------------------------ */

int free_frames_from_memory(frame_table_t *frame_table, int32_t pid) {
    int count = 0;
    for (int i = 0; i < frame_table->num_pframes; i++) {
        frame_desc_t *fd = &frame_table->frames[i];
        if (fd->pid == pid) {
            push_free_frame(&frame_table->free_stack, i);
            remove_from_eviction_array(&frame_table->eviction_order, i);
            if (fd->pte) fd->pte->pfn = INVALID_PFN;
            fd->pte = NULL;
            fd->pid = -1;
            fd->vpn = 0;
            count++;
        }
    }
    return count;
}

int swap_del(swap_hash_t *swap, int32_t pid, int32_t vpn) {
    uint64_t page_key = (((uint64_t)pid) << 32) | ((uint64_t)vpn);
    swapped_page_t *swapped_page = NULL;
    HASH_FIND(hh, swap->pages, &page_key, sizeof(uint64_t), swapped_page);
    if (!swapped_page) return 0;
    HASH_DEL(swap->pages, swapped_page);
    free(swapped_page);
    swap->num_swapped -= 1;
    return 1;
}

int free_frames_from_swap(swap_hash_t *swap, int32_t pid, int32_t pages) {
    int count = 0;
    for (int i = 0; i < pages; i++) {
        count += swap_del(swap, pid, i);
    }
    return count;
}

void free_pages(frame_table_t *frame_table, swap_hash_t *swap, pcb_t *pcb) {
    pthread_rwlock_wrlock(&vm_rwlock);
    int mem = free_frames_from_memory(frame_table, pcb->pid);
    int sw  = free_frames_from_swap(swap, pcb->pid, (int32_t)pcb->page_table.nvalid);
    for (uint32_t i = 0; i < pcb->page_table.nvalid; i++) {
        pcb->page_table.ptes[i].pfn = INVALID_PFN;
        pcb->page_table.ptes[i].present = 0;
    }
    printf("[VM %s] Process %d terminated: freed %d pframes from RAM, %d vpages from swap\n",
           get_eviction_algo_str(), pcb->pid, mem, sw);
    printf("[VM %s] Cumulative Stats: accesses=%d faults=%d swap-in=%d swap-out=%d fault-rate=%.3f\n",
           get_eviction_algo_str(), npageacc, npagefaults, nswapin, nswapout,
           npageacc ? (float)npagefaults / (float)npageacc : 0.0f);
    pthread_rwlock_unlock(&vm_rwlock);
}

void print_vm_stats_summary(void) {
    pthread_rwlock_rdlock(&vm_rwlock);
    printf("[VM %s] Final Summary -> accesses=%d faults=%d swap-in=%d swap-out=%d fault-rate=%.3f\n",
           get_eviction_algo_str(), npageacc, npagefaults, nswapin, nswapout,
           npageacc ? (float)npagefaults / (float)npageacc : 0.0f);
    pthread_rwlock_unlock(&vm_rwlock);
}

/* ------------------------------------------------------------------ */
/* Estrutura de ordem de evicção                                     */
/* ------------------------------------------------------------------ */

int init_eviction_arr(array_t *array, int num_pframes) {
    if (array == NULL || num_pframes <= 0) return -1;
    array->ids = malloc((size_t)num_pframes * sizeof(array_elem_t));
    if (array->ids == NULL) {
        printf("Cannot allocate memory for eviction array\n");
        return -1;
    }
    array->top = -1;
    array->max_size = num_pframes;
    array->last_index = 0;
    srand((unsigned)time(NULL));
    return 0;
}

int32_t fifo_eviction(array_t *fifo) {
    if (fifo == NULL || fifo->top < 0) return INVALID_PFN;
    int32_t pfn = fifo->ids[0].pfn;
    printf("   [POLICY FIFO] Selected oldest loaded PFN=%d (index 0)\n", pfn);
    for (int i = 1; i <= fifo->top; ++i) {
        fifo->ids[i - 1] = fifo->ids[i];
    }
    fifo->top--;
    if (fifo->last_index > fifo->top) fifo->last_index = 0;
    return pfn;
}

int update_eviction_array(array_t *eviction_arr, int pfn, uint32_t current_time_ms) {
    if (eviction_arr == NULL || pfn < 0) return 0;

    for (int i = 0; i <= eviction_arr->top; i++) {
        if (eviction_arr->ids[i].pfn == (uint32_t)pfn) {
            eviction_arr->ids[i].last_accessed = current_time_ms;
            eviction_arr->ids[i].use_bit = 1;
            return 1;
        }
    }

    if (eviction_arr->top >= (eviction_arr->max_size - 1)) {
        return 0;
    }

    eviction_arr->top++;
    eviction_arr->ids[eviction_arr->top].pfn           = pfn;
    eviction_arr->ids[eviction_arr->top].last_accessed = current_time_ms;
    eviction_arr->ids[eviction_arr->top].use_bit       = 1;
    return 1;
}

void remove_from_eviction_array(array_t *eviction_arr, int pfn) {
    if (eviction_arr == NULL) return;
    for (int i = 0; i <= eviction_arr->top; i++) {
        if (eviction_arr->ids[i].pfn == (uint32_t)pfn) {
            for (int j = i + 1; j <= eviction_arr->top; j++) {
                eviction_arr->ids[j - 1] = eviction_arr->ids[j];
            }
            eviction_arr->top--;
            if (eviction_arr->last_index > eviction_arr->top) {
                eviction_arr->last_index = 0;
            }
            return;
        }
    }
}

int32_t random_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;

    int index = rand() % (arr->top + 1);
    int32_t pfn = arr->ids[index].pfn;
    printf("   [POLICY RANDOM] Randomly picked index=%d -> PFN=%d\n", index, pfn);

    for (int i = index + 1; i <= arr->top; ++i) {
        arr->ids[i - 1] = arr->ids[i];
    }
    arr->top--;

    if (arr->last_index > arr->top) {
        arr->last_index = 0;
    }
    return pfn;
}

int32_t lru_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;

    int lru_index = 0;
    uint32_t min_time = arr->ids[0].last_accessed;

    for (int i = 1; i <= arr->top; i++) {
        if (arr->ids[i].last_accessed < min_time) {
            min_time = arr->ids[i].last_accessed;
            lru_index = i;
        }
    }

    int32_t pfn = arr->ids[lru_index].pfn;
    printf("   [POLICY LRU] Selected PFN=%d with oldest last_accessed=%u ms\n", pfn, min_time);

    for (int i = lru_index + 1; i <= arr->top; ++i) {
        arr->ids[i - 1] = arr->ids[i];
    }
    arr->top--;

    if (arr->last_index > arr->top) {
        arr->last_index = 0;
    }
    return pfn;
}

int32_t nru_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;

    int nru_index = -1;
    int did_reset = 0;

    for (int i = 0; i <= arr->top; i++) {
        if (arr->ids[i].use_bit == 0) {
            nru_index = i;
            break;
        }
    }

    if (nru_index == -1) {
        for (int i = 0; i <= arr->top; i++) {
            arr->ids[i].use_bit = 0;
        }
        nru_index = 0;
        did_reset = 1;
    }

    int32_t pfn = arr->ids[nru_index].pfn;
    printf("   [POLICY NRU] Selected PFN=%d (%s)\n",
           pfn, did_reset ? "all use_bits were 1 -> reset all to 0, picked index 0" : "found use_bit=0");

    for (int i = nru_index + 1; i <= arr->top; ++i) {
        arr->ids[i - 1] = arr->ids[i];
    }
    arr->top--;

    if (arr->last_index > arr->top) {
        arr->last_index = 0;
    }
    return pfn;
}

int32_t clock_eviction(array_t *arr) {
    if (arr == NULL || arr->top < 0) return INVALID_PFN;

    if (arr->last_index > arr->top || arr->last_index < 0) {
        arr->last_index = 0;
    }

    int clock_index = -1;
    int second_chances = 0;

    while (clock_index == -1) {
        if (arr->ids[arr->last_index].use_bit == 1) {
            arr->ids[arr->last_index].use_bit = 0;
            second_chances++;
            arr->last_index = (arr->last_index + 1) % (arr->top + 1);
        } else {
            clock_index = arr->last_index;
        }
    }

    int32_t pfn = arr->ids[clock_index].pfn;
    printf("   [POLICY CLOCK] Hand stopped at index=%d -> PFN=%d (gave %d second chances)\n",
           clock_index, pfn, second_chances);

    for (int i = clock_index + 1; i <= arr->top; ++i) {
        arr->ids[i - 1] = arr->ids[i];
    }
    arr->top--;

    if (arr->top < 0) {
        arr->last_index = 0;
    } else if (arr->last_index > arr->top) {
        arr->last_index = 0;
    } else {
        arr->last_index = clock_index;
    }
    return pfn;
}

int evict(array_t *eviction_arr) {
    switch (eviction_algo) {
        case FIFO:   return fifo_eviction(eviction_arr);
        case RANDOM: return random_eviction(eviction_arr);
        case LRU:    return lru_eviction(eviction_arr);
        case NRU:    return nru_eviction(eviction_arr);
        case CLOCK:  return clock_eviction(eviction_arr);
        default:
            printf("Eviction algorithm '%s' not implemented yet\n", get_eviction_algo_str());
            return INVALID_PFN;
    }
}
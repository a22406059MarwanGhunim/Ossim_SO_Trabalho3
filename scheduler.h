#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <signal.h>
#include "queue.h"

// Time-slice para Round-Robin (RR)
#define TIME_SLICE_MS 500

// Time-slices por nível de prioridade para MLFQ (3 níveis)
#define MLFQ_Q0_MS 100
#define MLFQ_Q1_MS 200
#define MLFQ_Q2_MS 400

typedef enum {
    SCHED_FIFO = 0,
    SCHED_RR,
    SCHED_MLFQ
} sched_algo_en;

int set_sched_algo(const char *name);
const char *get_sched_algo_str(void);

void finish_burst(uint32_t current_time_ms, queue_t *cq, pcb_t *task);

// Seleciona a próxima tarefa da ready_queue (bloqueia na cond_var se vazia)
pcb_t *sched_select_task(queue_t *rq, int core_id, volatile sig_atomic_t *keep_running);

// Calcula o quantum atribuído à tarefa conforme o escalonador ativo
uint32_t sched_get_quantum_ms(pcb_t *task);

// Trata o fim de um quantum ou conclusão do burst (preempção / promoção-despromoção / DONE)
void sched_handle_post_slice(uint32_t current_time_ms, queue_t *rq, queue_t *cq, pcb_t *task, int core_id);

#endif //SCHEDULER_H
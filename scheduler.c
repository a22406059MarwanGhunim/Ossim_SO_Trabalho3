#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "msg.h"

static const char *SCHED_NAMES[] = { "FIFO", "RR", "MLFQ", NULL };
static sched_algo_en sched_algo = SCHED_FIFO;

int set_sched_algo(const char *name) {
    for (int i = 0; SCHED_NAMES[i] != NULL; i++) {
        if (strcasecmp(SCHED_NAMES[i], name) == 0) {
            sched_algo = (sched_algo_en) i;
            return sched_algo;
        }
    }
    return -1;
}

const char *get_sched_algo_str(void) {
    return SCHED_NAMES[sched_algo];
}

void finish_burst(uint32_t current_time_ms, queue_t *cq, pcb_t *task) {
    msg_t msg = {
        .pid = task->pid,
        .request = PROCESS_REQUEST_DONE,
        .time_ms = current_time_ms
    };
    if (write(task->sockfd, &msg, sizeof(msg_t)) != sizeof(msg_t)) {
        perror("write DONE (burst)");
    }
    task->status = TASK_COMMAND;
    enqueue_pcb(cq, task);
}

/* Seleciona o PCB de maior prioridade (menor valor de priority: 0 -> 1 -> 2) para MLFQ */
static pcb_t *dequeue_highest_priority_unlocked(queue_t *rq) {
    if (!rq || !rq->head) return NULL;

    queue_elem_t *best = rq->head;
    queue_elem_t *curr = rq->head->next;

    while (curr != NULL) {
        if (curr->pcb->priority < best->pcb->priority) {
            best = curr;
            if (best->pcb->priority == 0) break; // Prioridade máxima possível
        }
        curr = curr->next;
    }

    pcb_t *task = best->pcb;
    remove_queue_elem(rq, best);
    free(best);
    return task;
}

pcb_t *sched_select_task(queue_t *rq, int core_id, volatile sig_atomic_t *keep_running) {
    pthread_mutex_lock(&rq->mutex);

    // Espera passiva na variável de condição até existir uma tarefa pronta ou o simulador encerrar
    while (rq->size == 0 && (*keep_running)) {
        pthread_cond_wait(&rq->cond, &rq->mutex);
    }

    if (!(*keep_running)) {
        pthread_mutex_unlock(&rq->mutex);
        return NULL;
    }

    pcb_t *task = NULL;
    if (sched_algo == SCHED_MLFQ) {
        task = dequeue_highest_priority_unlocked(rq);
    } else {
        // FIFO e RR retiram pela ordem de chegada na ready_queue
        task = dequeue_pcb_unlocked(rq);
    }

    if (task) {
        task->slice_start_ms = now_ms();
        uint32_t remaining = (task->time_ms > task->ellapsed_time_ms)
                             ? (task->time_ms - task->ellapsed_time_ms) : 0;

        if (sched_algo == SCHED_MLFQ) {
            printf("[CORE %d][SCHED MLFQ] Dispatched PID=%d from Queue Q%d (remaining=%u ms, quantum=%u ms)\n",
                   core_id, task->pid, task->priority, remaining, sched_get_quantum_ms(task));
        } else {
            printf("[CORE %d][SCHED %s] Dispatched PID=%d (total=%u ms, elapsed=%u ms, remaining=%u ms)\n",
                   core_id, get_sched_algo_str(), task->pid, task->time_ms, task->ellapsed_time_ms, remaining);
        }
    }

    pthread_mutex_unlock(&rq->mutex);
    return task;
}

uint32_t sched_get_quantum_ms(pcb_t *task) {
    uint32_t remaining = (task->time_ms > task->ellapsed_time_ms)
                         ? (task->time_ms - task->ellapsed_time_ms) : 0;

    switch (sched_algo) {
        case SCHED_FIFO:
            return remaining; // Não preemptivo: executa até ao fim
        case SCHED_RR:
            return (remaining < TIME_SLICE_MS) ? remaining : TIME_SLICE_MS;
        case SCHED_MLFQ: {
            uint32_t q = MLFQ_Q2_MS;
            if (task->priority == 0) q = MLFQ_Q0_MS;
            else if (task->priority == 1) q = MLFQ_Q1_MS;
            return (remaining < q) ? remaining : q;
        }
        default:
            return remaining;
    }
}

void sched_handle_post_slice(uint32_t current_time_ms, queue_t *rq, queue_t *cq, pcb_t *task, int core_id) {
    if (task->ellapsed_time_ms >= task->time_ms) {
        printf("[CORE %d][SCHED %s] PID=%d COMPLETED burst (%u/%u ms) -> sent DONE\n",
               core_id, get_sched_algo_str(), task->pid, task->ellapsed_time_ms, task->time_ms);
        finish_burst(current_time_ms, cq, task);
    } else {
        // O burst ainda não acabou -> Preempção (RR ou MLFQ)
        if (sched_algo == SCHED_MLFQ) {
            int old_prio = task->priority;
            if (task->priority < 2) {
                task->priority++;
            }
            printf("[CORE %d][SCHED MLFQ] PREEMPTED PID=%d (%u/%u ms done) -> demoted Q%d -> Q%d, back to ready_queue\n",
                   core_id, task->pid, task->ellapsed_time_ms, task->time_ms, old_prio, task->priority);
        } else {
            printf("[CORE %d][SCHED %s] PREEMPTED PID=%d (slice expired, %u/%u ms done) -> back to ready_queue\n",
                   core_id, get_sched_algo_str(), task->pid, task->ellapsed_time_ms, task->time_ms);
        }
        enqueue_pcb(rq, task);
    }
}
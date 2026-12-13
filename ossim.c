#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/errno.h>
#include <pthread.h>

#include "scheduler.h"
#include "virtmem.h"
#include "msg.h"
#include "queue.h"

static volatile sig_atomic_t keep_running = 1;

typedef struct {
    queue_t *command_queue;
    queue_t *ready_queue;
    queue_t *blocked_queue;
    frame_table_t *frame_table;
    swap_hash_t *swap;
    int server_fd;
    int threshold;
} sim_context_t;

typedef struct {
    int core_id;
    sim_context_t *ctx;
} core_worker_arg_t;

void handle_signal(int sig) {
    printf("\n[Signal] Caught signal %d — stopping concurrent simulator...\n", sig);
    keep_running = 0;
}

int parse_uint_arg(const char *name, const char *val, int min, int *out) {
    char *endptr;
    errno = 0;
    long v = strtol(val, &endptr, 10);
    if (errno != 0 || *endptr != '\0' || v < min) {
        fprintf(stderr, "Error: invalid number for %s: %s\n", name, val);
        return -1;
    }
    *out = (int)v;
    return 0;
}

int parse_args(int argc, char *argv[], int *cores, int *vpages, int *pframes, int *threshold) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cores") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--cores", argv[++i], 1, cores) < 0) return -1;
        } else if (strcmp(argv[i], "--vpages") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--vpages", argv[++i], 1, vpages) < 0) return -1;
        } else if (strcmp(argv[i], "--pframes") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--pframes", argv[++i], 1, pframes) < 0) return -1;
        } else if (strcmp(argv[i], "--threshold") == 0) {
            if (i + 1 >= argc || parse_uint_arg("--threshold", argv[++i], 0, threshold) < 0) return -1;
        } else if (strcmp(argv[i], "--vm") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --vm requires a name [FIFO, RANDOM, LRU, NRU, CLOCK]\n");
                return -1;
            }
            if (set_eviction_algo(argv[++i]) < 0) {
                fprintf(stderr, "Error: invalid / unimplemented eviction algo: %s\n", argv[i]);
                return -1;
            }
        } else if (strcmp(argv[i], "--sched") == 0) {
            if (i + 1 >= argc || set_sched_algo(argv[++i]) < 0) {
                fprintf(stderr, "Error: --sched requires [FIFO, RR, MLFQ]\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--cores N] [--sched FIFO|RR|MLFQ] [--vpages N] [--pframes N] "
                   "[--threshold N] [--vm FIFO|RANDOM|LRU|NRU|CLOCK]\n", argv[0]);
            return 1;
        } else {
            fprintf(stderr, "Unknown option: %s\nTry --help\n", argv[i]);
            return -1;
        }
    }
    return 0;
}

/* Thread 1: command_worker — recebe pedidos dos clientes e coloca na ready/blocked queue */
void *command_worker(void *arg) {
    sim_context_t *ctx = (sim_context_t *)arg;
    printf("[THREAD][command_worker] Started (tid=%lu)\n", (unsigned long)pthread_self());

    while (keep_running) {
        uint32_t now = now_ms();
        check_new_commands(ctx->command_queue, ctx->blocked_queue, ctx->ready_queue,
                           ctx->server_fd, now, ctx->frame_table, ctx->swap);
        usleep(2000); // 2 ms polling interval para não saturar o CPU
    }

    printf("[THREAD][command_worker] Exiting...\n");
    return NULL;
}

/* Thread 2: block_worker — monitoriza a blocked_queue e liberta processos cujo I/O acabou */
void *block_worker(void *arg) {
    sim_context_t *ctx = (sim_context_t *)arg;
    printf("[THREAD][block_worker] Started (tid=%lu)\n", (unsigned long)pthread_self());

    while (keep_running) {
        uint32_t now = now_ms();
        check_blocked_queue(ctx->blocked_queue, ctx->command_queue, now);
        usleep(TICKS_MS * 1000);
    }

    printf("[THREAD][block_worker] Exiting...\n");
    return NULL;
}

/* Thread 3 (x N cores): core_worker — retira bursts da ready_queue e simula a execução num CORE */
void *core_worker(void *arg) {
    core_worker_arg_t *carg = (core_worker_arg_t *)arg;
    int core_id = carg->core_id;
    sim_context_t *ctx = carg->ctx;

    printf("[THREAD][core_worker] CORE %d started (tid=%lu)\n", core_id, (unsigned long)pthread_self());

    while (keep_running) {
        // Espera na condition variable por um processo na ready_queue
        pcb_t *task = sched_select_task(ctx->ready_queue, core_id, &keep_running);
        if (!task) {
            continue;
        }

        // Acesso às páginas virtuais solicitadas pelo burst (protegido por rwlock)
        handle_pages_mt(core_id, task, ctx->frame_table, ctx->swap, ctx->threshold);

        // Simular execução no CORE durante o quantum atribuído
        uint32_t quantum = sched_get_quantum_ms(task);
        uint32_t executed_in_slice = 0;

        while (executed_in_slice < quantum && keep_running) {
            uint32_t step = TICKS_MS;
            if (quantum - executed_in_slice < step) {
                step = quantum - executed_in_slice;
            }
            usleep(step * 1000);
            executed_in_slice += step;
            task->ellapsed_time_ms += step;
        }

        if (!keep_running) {
            free(task->page_table.ptes);
            free(task);
            break;
        }

        // Verificar se o burst acabou ou se sofreu preempção (RR / MLFQ)
        sched_handle_post_slice(now_ms(), ctx->ready_queue, ctx->command_queue, task, core_id);
    }

    printf("[THREAD][core_worker] CORE %d exiting...\n", core_id);
    return NULL;
}

int main(int argc, char *argv[]) {
    int num_cores = 1;
    int num_vpages = 16;
    int num_pframes = 10;
    int min_pages_threshold = 3;

    int res = parse_args(argc, argv, &num_cores, &num_vpages, &num_pframes, &min_pages_threshold);
    if (res > 0) return EXIT_SUCCESS;
    if (res < 0) return EXIT_FAILURE;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("OSSIM (Concurrent): cores=%d, scheduler=%s, eviction=%s, vpages=%d, pframes=%d, threshold=%d\n",
           num_cores, get_sched_algo_str(), get_eviction_algo_str(),
           num_vpages, num_pframes, min_pages_threshold);

    queue_t command_queue;
    queue_t ready_queue;
    queue_t blocked_queue;
    init_queue(&command_queue);
    init_queue(&ready_queue);
    init_queue(&blocked_queue);

    frame_table_t *frame_table = create_frame_table(num_pframes);
    if (frame_table == NULL) {
        fprintf(stderr, "Failed to create frame table\n");
        return EXIT_FAILURE;
    }
    swap_hash_t swap = {0};

    int server_fd = setup_server_socket(SOCKET_PATH);
    if (server_fd < 0) {
        fprintf(stderr, "Failed to set up server socket\n");
        return EXIT_FAILURE;
    }
    printf("Scheduler server listening on %s...\n", SOCKET_PATH);
    reset_time();

    sim_context_t ctx = {
        .command_queue = &command_queue,
        .ready_queue = &ready_queue,
        .blocked_queue = &blocked_queue,
        .frame_table = frame_table,
        .swap = &swap,
        .server_fd = server_fd,
        .threshold = min_pages_threshold
    };

    // 1. Lançar thread command_worker
    pthread_t cmd_thread;
    if (pthread_create(&cmd_thread, NULL, command_worker, &ctx) != 0) {
        perror("pthread_create command_worker");
        return EXIT_FAILURE;
    }

    // 2. Lançar thread block_worker
    pthread_t blk_thread;
    if (pthread_create(&blk_thread, NULL, block_worker, &ctx) != 0) {
        perror("pthread_create block_worker");
        return EXIT_FAILURE;
    }

    // 3. Lançar N threads core_worker (uma por CORE)
    pthread_t *core_threads = malloc((size_t)num_cores * sizeof(pthread_t));
    core_worker_arg_t *core_args = malloc((size_t)num_cores * sizeof(core_worker_arg_t));
    for (int i = 0; i < num_cores; i++) {
        core_args[i].core_id = i;
        core_args[i].ctx = &ctx;
        if (pthread_create(&core_threads[i], NULL, core_worker, &core_args[i]) != 0) {
            perror("pthread_create core_worker");
            return EXIT_FAILURE;
        }
    }

    // Thread principal aguarda sinal de terminação (Ctrl+C)
    while (keep_running) {
        usleep(100000); // 100 ms
    }

    // Acordar todas as threads core_worker adormecidas na condition variable
    pthread_mutex_lock(&ready_queue.mutex);
    pthread_cond_broadcast(&ready_queue.cond);
    pthread_mutex_unlock(&ready_queue.mutex);

    // Esperar pela conclusão de todas as threads
    pthread_join(cmd_thread, NULL);
    pthread_join(blk_thread, NULL);
    for (int i = 0; i < num_cores; i++) {
        pthread_join(core_threads[i], NULL);
    }

    printf("[OSSIM] Cleaning up and shutting down...\n");
    print_vm_stats_summary();

    free(core_threads);
    free(core_args);
    close(server_fd);
    unlink(SOCKET_PATH);
    destroy_queue(&command_queue);
    destroy_queue(&ready_queue);
    destroy_queue(&blocked_queue);
    destroy_swap(&swap);
    free(frame_table->free_stack.ids);
    free(frame_table->eviction_order.ids);
    free(frame_table->frames);
    free(frame_table);

    printf("[OSSIM] Shutdown complete.\n");
    return 0;
}
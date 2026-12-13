#include "queue.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "debug.h"
#include "virtmem.h"

static uint32_t PID = 0;
static uint32_t start_time_ms = 0;

void reset_time(void) {
    start_time_ms = 0;
    start_time_ms = now_ms();
}

uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint32_t)(uint64_t)ts.tv_sec * 1000
         + (uint64_t)ts.tv_nsec / 1000000) - start_time_ms;
}

void init_queue(queue_t *q) {
    if (!q) return;
    q->head = NULL;
    q->tail = NULL;
    q->size = 0;
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->cond, NULL);
}

void destroy_queue(queue_t *q) {
    if (!q) return;
    pthread_mutex_lock(&q->mutex);
    while (q->head != NULL) {
        queue_elem_t *tmp = q->head;
        q->head = q->head->next;
        if (tmp->pcb) {
            free(tmp->pcb->page_table.ptes);
            free(tmp->pcb);
        }
        free(tmp);
    }
    q->tail = NULL;
    q->size = 0;
    pthread_mutex_unlock(&q->mutex);
    pthread_mutex_destroy(&q->mutex);
    pthread_cond_destroy(&q->cond);
}

pcb_t *new_pcb(pid_t pid, uint32_t sockfd, uint32_t time_ms) {
    pcb_t *new_task = malloc(sizeof(pcb_t));
    if (!new_task) return NULL;

    new_task->pid = pid;
    new_task->status = TASK_COMMAND;
    new_task->slice_start_ms = 0;
    new_task->sockfd = sockfd;
    new_task->time_ms = time_ms;
    new_task->ellapsed_time_ms = 0;
    new_task->last_update_time_ms = 0;
    new_task->priority = 0;

    new_task->requested_pages.count = 0;
    for (int i = 0; i < MAX_PAGES; i++) new_task->requested_pages.ids[i] = 0;
    if (create_page_table(&new_task->page_table, MAX_PAGES) < 0) {
        free(new_task);
        return NULL;
    }
    return new_task;
}

int enqueue_pcb_unlocked(queue_t* q, pcb_t* task) {
    queue_elem_t* elem = malloc(sizeof(queue_elem_t));
    if (!elem) return 0;

    elem->pcb = task;
    elem->next = NULL;

    if (q->tail) {
        q->tail->next = elem;
    } else {
        q->head = elem;
    }
    q->tail = elem;
    q->size++;
    return 1;
}

pcb_t* dequeue_pcb_unlocked(queue_t* q) {
    if (!q || !q->head) return NULL;

    queue_elem_t* node = q->head;
    pcb_t* task = node->pcb;

    q->head = node->next;
    if (!q->head)
        q->tail = NULL;

    free(node);
    q->size--;
    return task;
}

int enqueue_pcb(queue_t* q, pcb_t* task) {
    if (!q) return 0;
    pthread_mutex_lock(&q->mutex);
    int res = enqueue_pcb_unlocked(q, task);
    if (res) {
        pthread_cond_signal(&q->cond);
    }
    pthread_mutex_unlock(&q->mutex);
    return res;
}

pcb_t* dequeue_pcb(queue_t* q) {
    if (!q) return NULL;
    pthread_mutex_lock(&q->mutex);
    pcb_t *task = dequeue_pcb_unlocked(q);
    pthread_mutex_unlock(&q->mutex);
    return task;
}

queue_elem_t *remove_queue_elem(queue_t* q, queue_elem_t* elem) {
    queue_elem_t* it = q->head;
    queue_elem_t* prev = NULL;
    while (it != NULL) {
        if (it == elem) {
            if (prev) {
                prev->next = it->next;
            } else {
                q->head = it->next;
            }
            if (it == q->tail) {
                q->tail = prev;
            }
            q->size--;
            return it;
        }
        prev = it;
        it = it->next;
    }
    return NULL;
}

int setup_server_socket(const char *socket_path) {
    int server_fd;
    struct sockaddr_un addr;

    unlink(socket_path);

    if ((server_fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) {
        perror("socket");
        return -1;
    }

    memset(&addr, 0, sizeof(struct sockaddr_un));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (bind(server_fd, (struct sockaddr *) &addr, sizeof(struct sockaddr_un)) < 0) {
        perror("bind");
        close(server_fd);
        return -1;
    }

    if (listen(server_fd, MAX_CLIENTS) < 0) {
        perror("listen");
        close(server_fd);
        return -1;
    }

    int flags = fcntl(server_fd, F_GETFL, 0);
    if (flags != -1) {
        if (fcntl(server_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            perror("fcntl: set non-blocking");
        }
    }
    return server_fd;
}

ssize_t receive_msg(int sockfd, void *msg, ssize_t msg_len) {
    ssize_t want = msg_len;
    ssize_t off = 0;

    while (off < want) {
        ssize_t n = read(sockfd, ((char*)msg) + off, want - off);
        if (n > 0) {
            off += n;
            if (off == want) return off;
        }
        if (n == 0)  return -1; // peer closed
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            perror("read");
            return -1;
        }
    }
    return off;
}

void check_new_commands(queue_t *command_queue, queue_t *blocked_queue, queue_t *ready_queue,
                        int server_fd, uint32_t current_time_ms,
                        frame_table_t *frame_table, swap_hash_t *swap)
{
    // 1. Aceitar novas ligações de clientes
    int client_fd;
    do {
        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EMFILE || errno == ENFILE) {
                perror("accept: too many fds");
                break;
            }
            if (errno == EINTR)        continue;
            if (errno == ECONNABORTED) continue;
            if ((errno != EAGAIN) && (errno != EWOULDBLOCK)) {
                perror("accept");
            }
            break;
        }
        int flags = fcntl(client_fd, F_GETFL, 0);
        if (flags != -1) {
            if (fcntl(client_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
                perror("fcntl: set non-blocking");
            }
        }
        int fdflags = fcntl(client_fd, F_GETFD, 0);
        if (fdflags != -1) {
            fcntl(client_fd, F_SETFD, fdflags | FD_CLOEXEC);
        }

        uint32_t assigned_id = __sync_add_and_fetch(&PID, 1);
        printf("[CMD_WORKER] New client connected (fd=%d, temp_id=%u)\n", client_fd, assigned_id);

        pcb_t *pcb = new_pcb((int32_t)assigned_id, client_fd, 0);
        if (pcb) {
            enqueue_pcb(command_queue, pcb);
        }
    } while (client_fd > 0);

    // 2. Verificar mensagens dos clientes na command_queue (sem manter locks aninhados)
    pthread_mutex_lock(&command_queue->mutex);
    queue_elem_t *elem = command_queue->head;
    while (elem != NULL) {
        pcb_t *current_pcb = elem->pcb;
        msg_t msg;

        ssize_t n = receive_msg(current_pcb->sockfd, &msg, sizeof(msg_t));
        if (n == 0) {
            elem = elem->next;
            continue;
        }

        queue_elem_t *next = elem->next;
        remove_queue_elem(command_queue, elem);
        free(elem);
        elem = next;

        if (n < 0) {
            pthread_mutex_unlock(&command_queue->mutex);
            printf("[CMD_WORKER] Client disconnected (PID=%d, fd=%d)\n", current_pcb->pid, current_pcb->sockfd);
            free_pages(frame_table, swap, current_pcb);
            free(current_pcb->page_table.ptes);
            close(current_pcb->sockfd);
            free(current_pcb);
            pthread_mutex_lock(&command_queue->mutex);
            // Recomeçar do início pois a lista pode ter sido alterada durante o unlock
            elem = command_queue->head;
            continue;
        }

        // Libertamos o mutex da command_queue antes de interagir com outras filas
        pthread_mutex_unlock(&command_queue->mutex);

        if (msg.request == PROCESS_REQUEST_RUN) {
            current_pcb->pid = msg.pid;
            current_pcb->time_ms = msg.time_ms;
            current_pcb->ellapsed_time_ms = 0;
            current_pcb->status = TASK_RUNNING;
            current_pcb->priority = 0; // Novo burst começa na fila prioritária Q0 (MLFQ)
            current_pcb->requested_pages = msg.pages;

            printf("[CMD_WORKER] Received RUN from PID=%d (time=%u ms, pages=%u: [",
                   current_pcb->pid, current_pcb->time_ms, current_pcb->requested_pages.count);
            for (uint32_t i = 0; i < current_pcb->requested_pages.count; i++) {
                printf("%d%s", current_pcb->requested_pages.ids[i],
                       (i + 1 < current_pcb->requested_pages.count) ? ", " : "");
            }
            printf("]) -> enqueuing in ready_queue\n");

            enqueue_pcb(ready_queue, current_pcb);

        } else if (msg.request == PROCESS_REQUEST_BLOCK) {
            current_pcb->pid = msg.pid;
            current_pcb->time_ms = msg.time_ms;
            current_pcb->last_update_time_ms = current_time_ms;
            current_pcb->status = TASK_BLOCKED;

            printf("[CMD_WORKER] Received BLOCK from PID=%d (block_time=%u ms) -> enqueuing in blocked_queue\n",
                   current_pcb->pid, current_pcb->time_ms);

            enqueue_pcb(blocked_queue, current_pcb);

        } else {
            printf("[CMD_WORKER] Unexpected message (%d) from PID=%d\n", msg.request, current_pcb->pid);
            enqueue_pcb(command_queue, current_pcb);
            pthread_mutex_lock(&command_queue->mutex);
            elem = command_queue->head;
            continue;
        }

        // Enviar ACK de volta ao cliente
        msg_t ack_msg = {
            .pid = current_pcb->pid,
            .request = PROCESS_REQUEST_ACK,
            .time_ms = current_time_ms
        };
        if (write(current_pcb->sockfd, &ack_msg, sizeof(msg_t)) != sizeof(msg_t)) {
            perror("write ACK");
        }

        pthread_mutex_lock(&command_queue->mutex);
        elem = command_queue->head;
    }
    pthread_mutex_unlock(&command_queue->mutex);
}

void check_blocked_queue(queue_t *blocked_queue, queue_t *command_queue, uint32_t current_time_ms) {
    pthread_mutex_lock(&blocked_queue->mutex);
    queue_elem_t *elem = blocked_queue->head;
    while (elem != NULL) {
        pcb_t *pcb = elem->pcb;

        if (pcb->last_update_time_ms < current_time_ms) {
            uint32_t delta = current_time_ms - pcb->last_update_time_ms;
            if (pcb->time_ms > delta) {
                pcb->time_ms -= delta;
            } else {
                pcb->time_ms = 0;
            }
            pcb->last_update_time_ms = current_time_ms;
        }

        if (pcb->time_ms == 0) {
            queue_elem_t *tmp = elem;
            elem = elem->next;
            remove_queue_elem(blocked_queue, tmp);
            free(tmp);

            pthread_mutex_unlock(&blocked_queue->mutex);

            printf("[BLOCK_WORKER] PID=%d finished I/O BLOCK at t=%u ms -> sending DONE & returning to command_queue\n",
                   pcb->pid, current_time_ms);

            msg_t msg = {
                .pid = pcb->pid,
                .request = PROCESS_REQUEST_DONE,
                .time_ms = current_time_ms
            };
            if (write(pcb->sockfd, &msg, sizeof(msg_t)) != sizeof(msg_t)) {
                perror("write DONE (block)");
            }
            pcb->status = TASK_COMMAND;
            pcb->last_update_time_ms = current_time_ms;
            enqueue_pcb(command_queue, pcb);

            pthread_mutex_lock(&blocked_queue->mutex);
            elem = blocked_queue->head;
        } else {
            elem = elem->next;
        }
    }
    pthread_mutex_unlock(&blocked_queue->mutex);
}
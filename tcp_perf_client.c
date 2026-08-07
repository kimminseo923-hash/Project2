
#include "lwip/tcp.h"
#include "lwip/mem.h"
#include "xil_cache.h"
#include <stdint.h>
#include <string.h>

#define TCP_CONN_PORT      5001

#define IMAGE_BASE_ADDR    0x08000000U
#define TX_BASE_ADDR       0x10000000U

#define IMAGE_ROWS         128
#define IMAGE_COLS         256
#define MAX_IMAGES         200
#define IMAGE_PIXELS       (IMAGE_ROWS * IMAGE_COLS)
#define IMAGE_BYTES        (IMAGE_PIXELS * sizeof(uint32_t))
#define FRAME_BYTES        (4 + IMAGE_BYTES)

typedef enum {
    WAIT_HEADER,
    WAIT_PAYLOAD
} rx_state_t;

typedef struct {
    uint8_t  buffer[FRAME_BYTES];
    uint32_t idx;
    uint32_t received;
    rx_state_t state;
    uint8_t  tx_active;
    uint32_t tx_offset;
    uint32_t tx_total_size;
    volatile uint8_t dma_start_req;
} session_t;

static session_t session_store __attribute__((aligned(64)));
volatile session_t *global_session = &session_store;

static struct tcp_pcb *listen_pcb;
static struct tcp_pcb *active_pcb;

static void tcp_err_cb(void *arg, err_t err)
{
    (void)arg;
    (void)err;
    active_pcb = NULL;
}

static err_t send_images_to_pc(struct tcp_pcb *tpcb, session_t *s)
{
    if (tpcb == NULL) {
        return ERR_CONN;
    }

    err_t err = ERR_OK;
    uint32_t remain = s->tx_total_size - s->tx_offset;

    if (remain == 0) {
        s->tx_active = 0;
        return ERR_OK;
    }

    while (tcp_sndbuf(tpcb) > 0 && remain > 0) {
        uint16_t sndbuf_space = tcp_sndbuf(tpcb);
        uint16_t send_len = (remain > sndbuf_space) ? sndbuf_space : remain;

        err = tcp_write(tpcb, (void *)(TX_BASE_ADDR + s->tx_offset), send_len, 0);

        if (err != ERR_OK) {
            return err;
        }

        s->tx_offset += send_len;
        remain = s->tx_total_size - s->tx_offset;
    }

    return tcp_output(tpcb);
}

static err_t tcp_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    session_t *s = (session_t *)arg;
    (void)len;

    if (s && s->tx_active == 1) {
        return send_images_to_pc(tpcb, s);
    }

    return ERR_OK;
}

void trigger_pc_tx(uint32_t total_tx_bytes)
{
    session_t *s = (session_t *)global_session;

    if (active_pcb == NULL) {
        return;
    }

    Xil_DCacheInvalidateRange((UINTPTR)TX_BASE_ADDR, total_tx_bytes);

    s->tx_offset = 0;
    s->tx_total_size = total_tx_bytes;
    s->tx_active = 1;

    send_images_to_pc(active_pcb, s);
}



static err_t tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    session_t *s = (session_t *)arg;

    if (err != ERR_OK) {
        if (p) {
            pbuf_free(p);
        }
        return err;
    }

    if (!p) {
        active_pcb = NULL;
        tcp_close(tpcb);
        return ERR_OK;
    }

    uint16_t total_len = p->tot_len;
    struct pbuf *q = p;

    while (q != NULL) {
        uint8_t *src = (uint8_t *)q->payload;
        uint32_t left = q->len;

        while (left > 0) {
            uint32_t space = FRAME_BYTES - s->received;
            uint32_t n = (left < space) ? left : space;

            memcpy(&s->buffer[s->received], src, n);

            s->received += n;
            src += n;
            left -= n;

            if (s->received == FRAME_BYTES) {
                uint32_t image_idx;
                memcpy(&image_idx, s->buffer, 4);

                if (image_idx < MAX_IMAGES) {
                    uint32_t dst_addr = IMAGE_BASE_ADDR + image_idx * IMAGE_BYTES;
                    uint32_t *dst = (uint32_t *)dst_addr;

                    memcpy(dst, &s->buffer[4], IMAGE_BYTES);
                    Xil_DCacheFlushRange((UINTPTR)dst_addr, IMAGE_BYTES);

                    if (image_idx == 199) {
                        s->dma_start_req = 1;
                    }
                }
                s->received = 0;
            }
        }
        q = q->next;
    }

    tcp_recved(tpcb, total_len);
    pbuf_free(p);

    return ERR_OK;
}

static err_t tcp_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err)
{
    (void)arg;
    (void)err;

    session_t *s = (session_t *)global_session;
    memset((void *)s, 0, sizeof(session_t));
    s->state = WAIT_HEADER;

    active_pcb = newpcb;

    tcp_arg(newpcb, s);
    tcp_recv(newpcb, tcp_recv_cb);
    tcp_sent(newpcb, tcp_sent_cb);
    tcp_err(newpcb, tcp_err_cb);

    return ERR_OK;
}

void start_application(void)
{
    struct tcp_pcb *pcb = tcp_new();

    if (pcb == NULL) {
        return;
    }

    err_t err = tcp_bind(pcb, IP_ADDR_ANY, TCP_CONN_PORT);
    if (err != ERR_OK) {
        return;
    }

    listen_pcb = tcp_listen(pcb);
    if (listen_pcb == NULL) {
        tcp_close(pcb);
        return;
    }

    tcp_accept(listen_pcb, tcp_accept_cb);
}

#include "lwip/tcp.h"
#include "lwip/mem.h"
#include "xil_cache.h"
#include "xil_printf.h"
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

static struct tcp_pcb *listen_pcb = NULL;
static struct tcp_pcb *active_pcb = NULL;

static void tcp_err_cb(void *arg, err_t err)
{
    session_t *s = (session_t *)arg;

    (void)err;

    active_pcb = NULL;

    if (s != NULL) {
        s->tx_active = 0;
        s->tx_offset = 0;
        s->tx_total_size = 0;
    }
}

static err_t send_images_to_pc(struct tcp_pcb *tpcb, session_t *s)
{
    if ((tpcb == NULL) || (s == NULL)) {
        return ERR_CONN;
    }

    while (s->tx_offset < s->tx_total_size) {
        uint32_t remain = s->tx_total_size - s->tx_offset;
        u16_t sndbuf_space = tcp_sndbuf(tpcb);

        if (sndbuf_space == 0) {
            break;
        }

        u16_t send_len =
            (remain > (uint32_t)sndbuf_space) ?
            sndbuf_space :
            (u16_t)remain;

        /*
         * DMA0 결과는 TX_BASE_ADDR부터 연속 저장된다.
         * TCP_WRITE_FLAG_COPY를 사용해서 lwIP 송신 큐에 복사한다.
         */
        err_t err = tcp_write(
            tpcb,
            (const void *)((UINTPTR)TX_BASE_ADDR + s->tx_offset),
            send_len,
            TCP_WRITE_FLAG_COPY
        );

        /*
         * sndbuf 공간이 있어도 pbuf queue 제한으로 ERR_MEM이
         * 발생할 수 있다. ACK/poll 시 다시 시도한다.
         */
        if (err == ERR_MEM) {
            break;
        }

        if (err != ERR_OK) {
            xil_printf("tcp_write error = %d\r\n", (int)err);
            return err;
        }

        s->tx_offset += send_len;
    }

    /*
     * 모든 25 MiB가 lwIP queue에 들어갔으면,
     * DMA 결과 DDR를 더 이상 직접 참조하지 않으므로 tx_active 해제 가능.
     */
    if (s->tx_offset >= s->tx_total_size) {
        s->tx_active = 0;
        xil_printf("Ethernet TX queued complete: %u bytes\r\n",
                   (unsigned int)s->tx_total_size);
    }

    return tcp_output(tpcb);
}

static err_t tcp_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    session_t *s = (session_t *)arg;
    (void)len;

    if ((s != NULL) &&
        (s->tx_offset < s->tx_total_size)) {
        return send_images_to_pc(tpcb, s);
    }

    return ERR_OK;
}

static err_t tcp_poll_cb(void *arg, struct tcp_pcb *tpcb)
{
    session_t *s = (session_t *)arg;

    if ((s != NULL) &&
        (s->tx_offset < s->tx_total_size)) {
        return send_images_to_pc(tpcb, s);
    }

    return ERR_OK;
}

void trigger_pc_tx(uint32_t total_tx_bytes)
{
    session_t *s = (session_t *)global_session;

    if (active_pcb == NULL) {
        xil_printf("trigger_pc_tx: TCP connection not active\r\n");
        return;
    }

    if (total_tx_bytes == 0) {
        return;
    }

    /*
     * DMA0 S2MM이 TX_BASE_ADDR에 쓴 결과를 CPU/lwIP가 읽기 전에
     * cache invalidate.
     */
    Xil_DCacheInvalidateRange(
        (UINTPTR)TX_BASE_ADDR,
        total_tx_bytes
    );

    s->tx_offset = 0;
    s->tx_total_size = total_tx_bytes;
    s->tx_active = 1;

    xil_printf("\r\n=== ETHERNET TX START ===\r\n");
    xil_printf("ADDR : 0x%08x\r\n", (unsigned int)TX_BASE_ADDR);
    xil_printf("SIZE : %u bytes\r\n", (unsigned int)total_tx_bytes);

    err_t err = send_images_to_pc(active_pcb, s);

    if ((err != ERR_OK) && (err != ERR_MEM)) {
        xil_printf("Initial TCP TX error = %d\r\n", (int)err);
    }
}

static err_t tcp_recv_cb(
    void *arg,
    struct tcp_pcb *tpcb,
    struct pbuf *p,
    err_t err)
{
    session_t *s = (session_t *)arg;

    if (err != ERR_OK) {
        if (p != NULL) {
            pbuf_free(p);
        }
        return err;
    }

    if (p == NULL) {
        active_pcb = NULL;

        if (s != NULL) {
            s->tx_active = 0;
            s->tx_offset = 0;
            s->tx_total_size = 0;
        }

        tcp_close(tpcb);
        return ERR_OK;
    }

    u16_t total_len = p->tot_len;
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

                /*
                 * PC frame:
                 * [0..3]  image index
                 * [4..]   128 x 256 x 32-bit
                 */
                memcpy(&image_idx, s->buffer, sizeof(uint32_t));

                if (image_idx < MAX_IMAGES) {
                    UINTPTR dst_addr =
                        (UINTPTR)IMAGE_BASE_ADDR +
                        ((UINTPTR)image_idx * IMAGE_BYTES);

                    /*
                     * 데이터 포맷 변환 없이 PC가 보낸 32-bit word를
                     * 그대로 DDR에 저장한다.
                     */
                    memcpy(
                        (void *)dst_addr,
                        &s->buffer[4],
                        IMAGE_BYTES
                    );

                    /*
                     * CPU가 쓴 DDR를 DMA0 MM2S가 읽으므로 flush.
                     */
                    Xil_DCacheFlushRange(
                        dst_addr,
                        IMAGE_BYTES
                    );

                    /*
                     * 현재 PC 코드는 0 -> 199 순서로 보내므로
                     * 199가 저장되면 200장 수신 완료로 본다.
                     */
                    if (image_idx == (MAX_IMAGES - 1)) {
                        s->dma_start_req = 1;

                        xil_printf("\r\n");
                        xil_printf("============================\r\n");
                        xil_printf(" RX 200 IMAGES COMPLETE\r\n");
                        xil_printf(" DMA0 START REQUEST\r\n");
                        xil_printf("============================\r\n");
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

static err_t tcp_accept_cb(
    void *arg,
    struct tcp_pcb *newpcb,
    err_t err)
{
    (void)arg;

    if ((err != ERR_OK) || (newpcb == NULL)) {
        return ERR_VAL;
    }

    session_t *s = (session_t *)global_session;

    memset((void *)s, 0, sizeof(session_t));
    s->state = WAIT_HEADER;

    active_pcb = newpcb;

    tcp_arg(newpcb, s);
    tcp_recv(newpcb, tcp_recv_cb);
    tcp_sent(newpcb, tcp_sent_cb);
    tcp_err(newpcb, tcp_err_cb);

    /*
     * tcp_write ERR_MEM 재시도용.
     * interval 2 = lwIP poll 단위 기준.
     */
    tcp_poll(newpcb, tcp_poll_cb, 2);

    xil_printf("TCP client connected\r\n");

    return ERR_OK;
}

void start_application(void)
{
    struct tcp_pcb *pcb = tcp_new();

    if (pcb == NULL) {
        xil_printf("tcp_new failed\r\n");
        return;
    }

    err_t err = tcp_bind(
        pcb,
        IP_ADDR_ANY,
        TCP_CONN_PORT
    );

    if (err != ERR_OK) {
        xil_printf("tcp_bind failed = %d\r\n", (int)err);
        tcp_close(pcb);
        return;
    }

    listen_pcb = tcp_listen(pcb);

    if (listen_pcb == NULL) {
        xil_printf("tcp_listen failed\r\n");
        tcp_close(pcb);
        return;
    }

    tcp_accept(listen_pcb, tcp_accept_cb);

    xil_printf("TCP server listening on port %d\r\n",
               TCP_CONN_PORT);
}

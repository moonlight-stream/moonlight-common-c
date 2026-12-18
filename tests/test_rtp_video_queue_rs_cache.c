#include "Limelight-internal.h"
#include <rs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

int AppVersionQuad[4] = {7, 1, 431, 0};
STREAM_CONFIGURATION StreamConfig = {.packetSize = 1392};
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
LiLogMessage LogMessageCb = NULL;
uint32_t EncryptionFeaturesEnabled = 0;

static unsigned rs_new_calls = 0;
static unsigned rs_release_calls = 0;

static reed_solomon *test_reed_solomon_new(int ds, int ps) {
    rs_new_calls++;
    return reed_solomon_new(ds, ps);
}

static void test_reed_solomon_release(reed_solomon *rs) {
    if (rs != NULL) {
        rs_release_calls++;
    }
    reed_solomon_release(rs);
}

uint64_t PltGetMicroseconds(void) { return 1000000; }
uint64_t PltGetMillis(void) { return 1000; }
bool isReferenceFrameInvalidationEnabled(void) { return false; }
void connectionSawFrame(uint32_t n) { (void)n; }
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS s) { (void)s; }

static unsigned loss_count = 0;
void notifyFrameLost(unsigned int n, bool s) {
    (void)n;
    (void)s;
    loss_count++;
}

static unsigned delivered_count = 0;
static uint32_t expected_frame = 0;
static unsigned expected_data_shards = 0;
static uint8_t expected_payloads[255][1376];

void queueRtpPacket(PRTPV_QUEUE_ENTRY e) {
    uint8_t *buf = (uint8_t *)e->packet;
    PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(buf + 16);
    CHECK(nv->frameIndex == expected_frame);
    CHECK(delivered_count < expected_data_shards);
    CHECK(memcmp(buf + 32, expected_payloads[delivered_count], 1376) == 0);
    delivered_count++;
    free(e->packet);
}

#define reed_solomon_new test_reed_solomon_new
#define reed_solomon_release test_reed_solomon_release
#include "RtpVideoQueue.c"
#undef reed_solomon_new
#undef reed_solomon_release

static void send_frame_with_loss(
    PRTP_VIDEO_QUEUE queue,
    uint32_t frame_num,
    uint16_t *seq_num,
    unsigned data_shards,
    unsigned fec_pct,
    const unsigned *drop_data_indices,
    unsigned num_drop_data,
    unsigned send_parity_count
) {
    unsigned parity_shards = (data_shards * fec_pct + 99) / 100;
    unsigned total_shards = data_shards + parity_shards;
    int receive_size = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE; // 1392 + 16 = 1408
    int packet_buf_size = receive_size + (int)sizeof(RTPV_QUEUE_ENTRY);

    CHECK(total_shards <= 255);
    CHECK(send_parity_count <= parity_shards);

    uint8_t *raw_shards[255];
    for (unsigned i = 0; i < total_shards; i++) {
        raw_shards[i] = calloc(1, (size_t)receive_size);
        CHECK(raw_shards[i] != NULL);
    }

    uint16_t base_seq = *seq_num;
    for (unsigned i = 0; i < data_shards; i++) {
        PRTP_PACKET rtp = (PRTP_PACKET)raw_shards[i];
        rtp->header = 0x90;
        rtp->packetType = 0;
        rtp->sequenceNumber = (uint16_t)(base_seq + i);
        rtp->timestamp = frame_num * 1500;
        rtp->ssrc = 0;

        PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(raw_shards[i] + 16);
        nv->streamPacketIndex = LE32((uint32_t)(base_seq + i) << 8);
        nv->frameIndex = LE32(frame_num);
        nv->flags = FLAG_CONTAINS_PIC_DATA | (i == 0 ? FLAG_SOF : 0) | (i == data_shards - 1 ? FLAG_EOF : 0);
        nv->extraFlags = 0;
        nv->multiFecFlags = 0x10;
        nv->multiFecBlocks = 0x00;
        nv->fecInfo = LE32((i << 12) | (data_shards << 22) | (fec_pct << 4));

        for (unsigned k = 0; k < 1376; k++) {
            uint8_t val = (uint8_t)((frame_num * 31 + i * 17 + k) & 0xff);
            raw_shards[i][32 + k] = val;
            expected_payloads[i][k] = val;
        }
    }

    reed_solomon *enc = reed_solomon_new((int)data_shards, (int)parity_shards);
    CHECK(enc != NULL);
    CHECK(reed_solomon_encode(enc, raw_shards, (int)total_shards, receive_size) == 0);
    reed_solomon_release(enc);

    for (unsigned p = 0; p < parity_shards; p++) {
        unsigned idx = data_shards + p;
        PRTP_PACKET rtp = (PRTP_PACKET)raw_shards[idx];
        rtp->header = 0x90;
        rtp->packetType = 0;
        rtp->sequenceNumber = (uint16_t)(base_seq + idx);
        PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(raw_shards[idx] + 16);
        nv->frameIndex = LE32(frame_num);
        nv->multiFecFlags = 0x10;
        nv->multiFecBlocks = 0x00;
        nv->fecInfo = LE32((idx << 12) | (data_shards << 22) | (fec_pct << 4));
    }

    expected_frame = frame_num;
    expected_data_shards = data_shards;
    delivered_count = 0;

    // Feed data shards except dropped ones
    for (unsigned i = 0; i < data_shards; i++) {
        bool drop = false;
        for (unsigned d = 0; d < num_drop_data; d++) {
            if (drop_data_indices[d] == i) {
                drop = true;
                break;
            }
        }
        if (drop) {
            continue;
        }

        uint8_t *buf = malloc((size_t)packet_buf_size);
        CHECK(buf != NULL);
        memcpy(buf, raw_shards[i], (size_t)receive_size);
        PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(buf + receive_size);
        int rc = RtpvAddPacket(queue, (PRTP_PACKET)buf, receive_size, entry);
        if (rc != RTPF_RET_QUEUED) {
            free(buf);
        }
    }

    // Feed send_parity_count parity shards
    for (unsigned p = 0; p < send_parity_count; p++) {
        unsigned idx = data_shards + p;
        uint8_t *buf = malloc((size_t)packet_buf_size);
        CHECK(buf != NULL);
        memcpy(buf, raw_shards[idx], (size_t)receive_size);
        PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(buf + receive_size);
        int rc = RtpvAddPacket(queue, (PRTP_PACKET)buf, receive_size, entry);
        if (rc != RTPF_RET_QUEUED) {
            free(buf);
        }
    }

    CHECK(delivered_count == data_shards);
    CHECK(loss_count == 0);
    CHECK(queue->currentFrameNumber == frame_num + 1);

    for (unsigned i = 0; i < total_shards; i++) {
        free(raw_shards[i]);
    }
    *seq_num = (uint16_t)(base_seq + total_shards);
}

int main(void) {
    RTP_VIDEO_QUEUE queue;
    RtpvInitializeQueue(&queue);
    CHECK(queue.rs == NULL);

    uint16_t seq = 1;

    // Frames 1..5: repeated loss recoveries at unchanged dimensions (228, 23).
    // Note: in FEC_VALIDATION_MODE (LC_DEBUG), 1 extra parity shard is required.
    unsigned drops1[] = {0};
    unsigned drops2[] = {5, 100};
    unsigned drops3[] = {227};
    unsigned drops4[] = {10, 50, 150};
    unsigned drops5[] = {42};

    send_frame_with_loss(&queue, 1, &seq, 228, 10, drops1, 1, 2);
    CHECK(rs_new_calls == 1);
    CHECK(rs_release_calls == 0);
    reed_solomon *first_rs = queue.rs;
    CHECK(first_rs != NULL);
    CHECK(first_rs->ds == 228 && first_rs->ps == 23);

    send_frame_with_loss(&queue, 2, &seq, 228, 10, drops2, 2, 3);
    CHECK(rs_new_calls == 1);
    CHECK(rs_release_calls == 0);
    CHECK(queue.rs == first_rs);

    send_frame_with_loss(&queue, 3, &seq, 228, 10, drops3, 1, 2);
    CHECK(rs_new_calls == 1);
    CHECK(rs_release_calls == 0);
    CHECK(queue.rs == first_rs);

    send_frame_with_loss(&queue, 4, &seq, 228, 10, drops4, 3, 4);
    CHECK(rs_new_calls == 1);
    CHECK(rs_release_calls == 0);
    CHECK(queue.rs == first_rs);

    send_frame_with_loss(&queue, 5, &seq, 228, 10, drops5, 1, 2);
    CHECK(rs_new_calls == 1);
    CHECK(rs_release_calls == 0);
    CHECK(queue.rs == first_rs);

    // Frame 6: both data and parity dimensions change (228, 23) -> (114, 12)
    unsigned drops6[] = {3, 77};
    send_frame_with_loss(&queue, 6, &seq, 114, 10, drops6, 2, 3);
    CHECK(rs_new_calls == 2);
    CHECK(rs_release_calls == 1);
    reed_solomon *second_rs = queue.rs;
    CHECK(second_rs != NULL);
    CHECK(second_rs->ds == 114 && second_rs->ps == 12);

    // Frame 7: unchanged (114, 12) -> reuses cached codec
    unsigned drops7[] = {0};
    send_frame_with_loss(&queue, 7, &seq, 114, 10, drops7, 1, 2);
    CHECK(rs_new_calls == 2);
    CHECK(rs_release_calls == 1);
    CHECK(queue.rs == second_rs);

    // Frame 8: parity dimension changes while data dimension stays 114: (114, 12) -> (114, 23)
    send_frame_with_loss(&queue, 8, &seq, 114, 20, drops7, 1, 2);
    CHECK(rs_new_calls == 3);
    CHECK(rs_release_calls == 2);
    CHECK(queue.rs != NULL);
    CHECK(queue.rs->ds == 114 && queue.rs->ps == 23);

    // Frame 9: change to (20, 2) at 10% FEC
    unsigned drops9[] = {1};
    send_frame_with_loss(&queue, 9, &seq, 20, 10, drops9, 1, 2);
    CHECK(rs_new_calls == 4);
    CHECK(rs_release_calls == 3);
    CHECK(queue.rs != NULL);
    CHECK(queue.rs->ds == 20 && queue.rs->ps == 2);

    // Frame 10: data dimension changes while parity dimension stays 2: (20, 2) -> (10, 2) at 20% FEC
    send_frame_with_loss(&queue, 10, &seq, 10, 20, drops9, 1, 2);
    CHECK(rs_new_calls == 5);
    CHECK(rs_release_calls == 4);
    CHECK(queue.rs != NULL);
    CHECK(queue.rs->ds == 10 && queue.rs->ps == 2);

    // Cleanup frees cached codec and is idempotent
    RtpvCleanupQueue(&queue);
    CHECK(queue.rs == NULL);
    CHECK(rs_release_calls == 5);
    RtpvCleanupQueue(&queue);
    CHECK(rs_release_calls == 5);

    printf("ALL RTPV RS CACHE TESTS PASSED (rs_new=%u, rs_release=%u)\n", rs_new_calls, rs_release_calls);
    return 0;
}

// White-box input tests. Include the two send-side units instead of exposing
// test hooks for SDP and the private queue. No send thread, socket or desktop.
#include "../src/InputStream.c"
#include "../src/RtspConnection.c"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

static void openStream(void) {
    AppVersionQuad[3] = -1;
    CHECK(initializeInputStream() == 0);
    setMacGestureSupport("v=0\r\na=x-ss-general.macGestureEvents:1\r\n");
    atomic_store(&initialized, true);
}

static void closeStream(void) {
    atomic_store(&initialized, false);
    LbqSignalQueueShutdown(&packetHolderFreeList);
    LbqSignalQueueDrain(&packetQueue);
    destroyInputStream();
}

static PPACKET_HOLDER nextMousePacket(void) {
    PPACKET_HOLDER holder;
    CHECK(LbqPollQueueElement(&packetQueue, (void**)&holder) == LBQ_SUCCESS);
    CHECK(holder->channelId == CTRL_CHANNEL_MOUSE);
    CHECK(holder->enetPacketFlags == ENET_PACKET_FLAG_RELIABLE);
    return holder;
}

static void expectGesture(const uint8_t* data, size_t length) {
    PPACKET_HOLDER holder = nextMousePacket();
    CHECK(PACKET_SIZE(holder) == length + 8);
    CHECK(memcmp(&holder->packet.header.magic, "MGT1", 4) == 0);
    if (length) {
        CHECK(memcmp((uint8_t*)holder + offsetof(PACKET_HOLDER, packet) + 8, data, length) == 0);
    }
    freePacketHolder(holder);
}

static void queueBoundary(int count) {
    uint8_t record[296] = {0};
    openStream();
    CHECK(LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT) == 0);
    for (int i = 1; i < count; i++) {
        record[0] = (uint8_t)i;
        CHECK(LiSendMacGestureEvent(record, sizeof(record)) == 0);
    }
    if (count == MAX_QUEUED_INPUT_PACKETS) {
        CHECK(LiSendMacGestureEvent(record, sizeof(record)) == LBQ_BOUND_EXCEEDED);
    }

    // Losing focus destroys the capture object. Cancellation must be queued
    // before the consumer resumes, not deferred until another event or stop.
    CHECK(LiSendMacGestureEvent(NULL, 0) == 0);
    CHECK(LbqGetItemCount(&packetQueue) == count + 1);
    CHECK(LiSendMacGestureEvent(record, sizeof(record)) == LBQ_BOUND_EXCEEDED);
    if (count == MAX_QUEUED_INPUT_PACKETS) {
        CHECK(LiSendMacGestureEvent(NULL, 0) == LBQ_BOUND_EXCEEDED);
        CHECK(LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT) == LBQ_BOUND_EXCEEDED);
    }
    PPACKET_HOLDER button = nextMousePacket();
    CHECK(button->packet.header.magic == LE32(MOUSE_BUTTON_DOWN_EVENT_MAGIC));
    freePacketHolder(button);
    for (int i = 1; i < count; i++) {
        record[0] = (uint8_t)i;
        expectGesture(record, sizeof(record));
    }
    // Resume capture while the previous cancel is still pending.
    CHECK(LiSendMacGestureEvent(record, sizeof(record)) == 0);
    CHECK(LiSendMacGestureEvent(NULL, 0) == 0);
    expectGesture(NULL, 0);
    expectGesture(record, sizeof(record));
    expectGesture(NULL, 0);
    CHECK(LbqGetItemCount(&packetQueue) == 0);
    LbqSignalQueueDrain(&packetQueue);
    CHECK(LiSendMacGestureEvent(NULL, 0) == LBQ_INTERRUPTED);
    closeStream();
    CHECK(LiSendMacGestureEvent(NULL, 0) == -2);
}

static void messageSizes(void) {
    uint8_t record[296] = {0};
    openStream();
    CHECK(LiSendMacGestureEvent(record, sizeof(record) - 1) == -1);
    CHECK(LiSendMacGestureEvent(record, sizeof(record) + 1) == -1);
    CHECK(LiSendMacGestureEvent(record, SIZE_MAX) == -1);
    CHECK(LiSendMacGestureEvent(NULL, sizeof(record)) == -1);
    CHECK(LiSendMacGestureEvent(record, 0) == -1);
    CHECK(LbqGetItemCount(&packetQueue) == 0);
    CHECK(LI_MAC_GESTURE_MAX_SIZE == sizeof(record));
    CHECK(LiSendMacGestureEvent(record, sizeof(record)) == 0);
    expectGesture(record, sizeof(record));
    closeStream();
}

static void negotiation(void) {
    const char* unsupported[] = {
        NULL, "", "a=x-ss-general.featureFlags:4\n", "a=x-ss-general.macGestureEvents:11\n",
        "a=x-ss-general.macGestureEvents:1x", "x-a=x-ss-general.macGestureEvents:1",
        "a=x-ss-general.macGestureEvents:1\r\na=x-ss-general.macGestureEvents:0\r\n",
        "a=x-ss-general.macGestureEvents:2\na=x-ss-general.macGestureEvents:1\n",
        "a=x-ss-general.macGestureEvents:1\na=x-ss-general.macGestureEvents:1\n",
    };
    openStream();
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
        setMacGestureSupport("v=0\na=x-ss-general.macGestureEvents:1\n");
        CHECK(LiSupportsMacGestureEvents());
        setMacGestureSupport(unsupported[i]);
        CHECK(!LiSupportsMacGestureEvents());
        CHECK(LiSendMacGestureEvent(NULL, 0) == LI_ERR_UNSUPPORTED);
    }
    setMacGestureSupport("a=x-ss-general.macGestureEvents:1");
    CHECK(LiSupportsMacGestureEvents());
    AppVersionQuad[3] = 0;
    CHECK(!LiSupportsMacGestureEvents());
    CHECK(LiSendMacGestureEvent(NULL, 0) == LI_ERR_UNSUPPORTED);
    AppVersionQuad[3] = -1;
    CHECK(LbqGetItemCount(&packetQueue) == 0);
    closeStream();
    CHECK(!LiSupportsMacGestureEvents());
}

// Once the regular queue fills, multiple producers must not be able to
// consume the same terminal slot. Neither may displace an accepted update.
static PLT_EVENT start;

static void cancelOnSignal(void* result) {
    PltWaitForEvent(&start);
    *(int*)result = LiSendMacGestureEvent(NULL, 0);
}

static void concurrentCancel(void) {
    PLT_THREAD threads[2];
    int result[2];
    uint8_t record[296] = {0};
    openStream();
    for (int i = 0; i < MAX_QUEUED_INPUT_PACKETS; i++) {
        CHECK(LiSendMacGestureEvent(record, sizeof(record)) == 0);
    }
    CHECK(PltCreateEvent(&start) == 0);
    for (int i = 0; i < 2; i++) {
        CHECK(PltCreateThread("Cancel", cancelOnSignal, &result[i], &threads[i]) == 0);
    }
    PltSetEvent(&start);
    for (int i = 0; i < 2; i++) {
        PltJoinThread(&threads[i]);
    }
    PltCloseEvent(&start);
    CHECK((result[0] == 0 && result[1] == LBQ_BOUND_EXCEEDED) ||
          (result[1] == 0 && result[0] == LBQ_BOUND_EXCEEDED));
    for (int i = 0; i < MAX_QUEUED_INPUT_PACKETS; i++) {
        expectGesture(record, sizeof(record));
    }
    expectGesture(NULL, 0);
    CHECK(LbqGetItemCount(&packetQueue) == 0);
    closeStream();
}

int main(void) {
    concurrentCancel();
    negotiation();
    messageSizes();
    queueBoundary(MAX_QUEUED_INPUT_PACKETS - 1);
    queueBoundary(MAX_QUEUED_INPUT_PACKETS);
    puts("PASS bounded input queue, cancellation, FIFO, recovery and shutdown");
    return 0;
}

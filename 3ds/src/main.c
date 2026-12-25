#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <errno.h>
#include <stdint.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>

// --------------------------------------------------
// CONFIGURATION
// --------------------------------------------------

#define MAC_PORT 5001

// Automatic discovery of the Mac (must match receiver.py).
#define DISCOVERY_PORT 5002
#define DISCOVERY_REQUEST "VIEWMORPH_DISCOVER"
#define DISCOVERY_REPLY "VIEWMORPH_HERE"
#define DISCOVERY_TIMEOUT_MS 1000

#define CAMERA_WIDTH 400
#define CAMERA_HEIGHT 240
#define CAMERA_FRAME_SIZE (CAMERA_WIDTH * CAMERA_HEIGHT * 2)

#define STREAM_WIDTH 200
#define STREAM_HEIGHT 120
#define STREAM_FRAME_SIZE (STREAM_WIDTH * STREAM_HEIGHT * 2)

#define SOC_ALIGN 0x1000
#define SOC_BUFFER_SIZE 0x100000

#define WAIT_TIMEOUT 1000000000ULL
#define FRAME_BUFFER_COUNT 3
#define NETWORK_THREAD_STACK (32 * 1024)
#define NETWORK_THREAD_PRIORITY 0x2D

// --------------------------------------------------
// CAMERA SELECTION
// --------------------------------------------------

typedef enum {
    CAMERA_BACK = 0,
    CAMERA_FRONT = 1
} CameraMode;

static CameraMode currentCamera = CAMERA_BACK;

static u32 get_camera_selection(void)
{
    return currentCamera == CAMERA_FRONT ? SELECT_IN1 : SELECT_OUT1;
}

// --------------------------------------------------
// GLOBAL RESOURCES
// --------------------------------------------------

static u32 *socBuffer = NULL;
static int connection = -1;
static int socInitialized = 0;

static int acInitialized = 0;
static int camInitialized = 0;
static int camActivated = 0;
static int camCapturing = 0;

static Handle cameraErrorEvent = 0;
static Handle cameraReceiveEvent = 0;
static u32 cameraTransferSize = 0;

static volatile int running = 1;
static volatile int networkFailed = 0;
static Thread networkThread = NULL;

typedef enum {
    SLOT_FREE = 0,
    SLOT_WRITING,
    SLOT_QUEUED,
    SLOT_SENDING
} FrameSlotState;

typedef struct {
    u8 *data;
    FrameSlotState state;
} FrameSlot;

static FrameSlot frameSlots[FRAME_BUFFER_COUNT];
static int frameQueue[FRAME_BUFFER_COUNT];
static int queueHead = 0;
static int queueTail = 0;
static int queueCount = 0;
static LightLock queueLock;

// --------------------------------------------------
// NETWORK
// --------------------------------------------------

static int send_all(int sock, const void *data, size_t size)
{
    const u8 *buffer = (const u8 *)data;

    while (size > 0) {
        ssize_t sent = send(sock, buffer, size, 0);

        if (sent < 0 && errno == EINTR) {
            continue;
        }

        if (sent <= 0) {
            return -1;
        }

        buffer += sent;
        size -= (size_t)sent;
    }

    return 0;
}

// Broadcasts a request on the local network and waits for receiver.py
// to answer. The Mac's IP is the address the answer came from.
// Retries until the Mac is found or START is pressed.
static int find_mac_ip(struct in_addr *macAddress)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        printf("Discovery socket error: %d\n", errno);
        return -1;
    }

    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(DISCOVERY_PORT);
    local.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        printf("Discovery bind error: %d\n", errno);
        close(sock);
        return -1;
    }

    struct sockaddr_in target;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port = htons(DISCOVERY_PORT);

    // Use this network's broadcast address, which changes with the network.
    if (SOCU_GetIPInfo(NULL, NULL, &target.sin_addr) != 0) {
        target.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    }

    printf("Searching for Mac...\n");
    printf("Press START to cancel.\n");

    int found = -1;

    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) {
            break;
        }

        if (sendto(sock, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST), 0,
                   (struct sockaddr *)&target, sizeof(target)) < 0) {
            printf("Discovery send error: %d\n", errno);
            svcSleepThread(1000000000ULL);
            continue;
        }

        struct pollfd waiting = { .fd = sock, .events = POLLIN, .revents = 0 };

        if (poll(&waiting, 1, DISCOVERY_TIMEOUT_MS) <= 0) {
            continue;
        }

        char reply[64];
        struct sockaddr_in sender;
        socklen_t senderLength = sizeof(sender);

        ssize_t length = recvfrom(sock, reply, sizeof(reply) - 1, 0,
                                  (struct sockaddr *)&sender, &senderLength);
        if (length <= 0) {
            continue;
        }

        reply[length] = '\0';

        if (strcmp(reply, DISCOVERY_REPLY) == 0) {
            *macAddress = sender.sin_addr;
            printf("Found Mac at %s\n", inet_ntoa(sender.sin_addr));
            found = 0;
            break;
        }
    }

    close(sock);
    return found;
}

static int connect_to_mac(void)
{
    struct sockaddr_in server;

    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_port = htons(MAC_PORT);

    if (find_mac_ip(&server.sin_addr) < 0) {
        return -1;
    }

    connection = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (connection < 0) {
        printf("Socket error: %d\n", errno);
        return -1;
    }

    printf("Connecting to Mac...\n");

    if (connect(connection, (struct sockaddr *)&server, sizeof(server)) < 0) {
        printf("Connection failed: %d\n", errno);
        return -1;
    }

    printf("Connected to Mac!\n");
    return 0;
}

static int send_frame(const u8 *frame)
{
    u32 header = htonl(STREAM_FRAME_SIZE);

    if (send_all(connection, &header, sizeof(header)) < 0) {
        return -1;
    }

    if (send_all(connection, frame, STREAM_FRAME_SIZE) < 0) {
        return -1;
    }

    return 0;
}

// --------------------------------------------------
// FRAME QUEUE
// --------------------------------------------------

static int reserve_frame_slot(void)
{
    int slot = -1;

    LightLock_Lock(&queueLock);

    for (int i = 0; i < FRAME_BUFFER_COUNT; i++) {
        if (frameSlots[i].state == SLOT_FREE) {
            frameSlots[i].state = SLOT_WRITING;
            slot = i;
            break;
        }
    }

    LightLock_Unlock(&queueLock);
    return slot;
}

static void publish_frame_slot(int slot)
{
    LightLock_Lock(&queueLock);

    frameSlots[slot].state = SLOT_QUEUED;
    frameQueue[queueTail] = slot;
    queueTail = (queueTail + 1) % FRAME_BUFFER_COUNT;
    queueCount++;

    LightLock_Unlock(&queueLock);
}

static int acquire_queued_frame(void)
{
    int slot = -1;

    LightLock_Lock(&queueLock);

    if (queueCount > 0) {
        slot = frameQueue[queueHead];
        queueHead = (queueHead + 1) % FRAME_BUFFER_COUNT;
        queueCount--;
        frameSlots[slot].state = SLOT_SENDING;
    }

    LightLock_Unlock(&queueLock);
    return slot;
}

static void release_frame_slot(int slot)
{
    LightLock_Lock(&queueLock);
    frameSlots[slot].state = SLOT_FREE;
    LightLock_Unlock(&queueLock);
}

static int pending_frame_count(void)
{
    int count;

    LightLock_Lock(&queueLock);
    count = queueCount;
    LightLock_Unlock(&queueLock);

    return count;
}

// --------------------------------------------------
// NETWORK CONSUMER THREAD
// --------------------------------------------------

static void network_thread_main(void *arg)
{
    (void)arg;

    while (running || pending_frame_count() > 0) {
        int slot = acquire_queued_frame();

        if (slot < 0) {
            svcSleepThread(1000000ULL);
            continue;
        }

        if (send_frame(frameSlots[slot].data) < 0) {
            networkFailed = 1;
            running = 0;
            release_frame_slot(slot);
            break;
        }

        release_frame_slot(slot);
    }
}

// --------------------------------------------------
// FRAME DOWNSAMPLING
// --------------------------------------------------

static void downsample_frame(const u16 *source, u16 *destination)
{
    for (int y = 0; y < STREAM_HEIGHT; y++) {
        for (int x = 0; x < STREAM_WIDTH; x++) {
            int sourceIndex = (y * 2) * CAMERA_WIDTH + (x * 2);
            int destinationIndex = y * STREAM_WIDTH + x;
            destination[destinationIndex] = source[sourceIndex];
        }
    }
}

// --------------------------------------------------
// 3DS CAMERA PREVIEW
// --------------------------------------------------

static void draw_camera_preview(const u16 *image)
{
    u8 *framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);

    for (int y = 0; y < CAMERA_HEIGHT; y++) {
        for (int x = 0; x < CAMERA_WIDTH; x++) {
            int screenY = CAMERA_HEIGHT - 1 - y;
            u32 screenIndex = (screenY + x * CAMERA_HEIGHT) * 3;
            u16 pixel = image[y * CAMERA_WIDTH + x];

            // Preserve the RGB565-to-framebuffer mapping verified on your console.
            u8 red = (pixel & 0x1F) << 3;
            u8 green = ((pixel >> 5) & 0x3F) << 2;
            u8 blue = ((pixel >> 11) & 0x1F) << 3;

            framebuffer[screenIndex] = red;
            framebuffer[screenIndex + 1] = green;
            framebuffer[screenIndex + 2] = blue;
        }
    }

    gfxFlushBuffers();
    gspWaitForVBlank();
    gfxSwapBuffers();
}

// --------------------------------------------------
// CAMERA INITIALIZATION
// --------------------------------------------------

static int configure_camera(void)
{
    Result result;
    u32 cameraSelection = get_camera_selection();

    printf("Configuring %s camera...\n",
        currentCamera == CAMERA_FRONT ? "FRONT" : "BACK");

    result = CAMU_SetSize(cameraSelection, SIZE_CTR_TOP_LCD, CONTEXT_A);
    if (R_FAILED(result)) {
        printf("Camera size failed: %08lX\n", (unsigned long)result);
        return -1;
    }

    result = CAMU_SetOutputFormat(cameraSelection, OUTPUT_RGB_565, CONTEXT_A);
    if (R_FAILED(result)) {
        printf("Camera format failed.\n");
        return -1;
    }

    CAMU_SetFrameRate(cameraSelection, FRAME_RATE_30);
    CAMU_SetNoiseFilter(cameraSelection, true);
    CAMU_SetAutoExposure(cameraSelection, true);
    CAMU_SetAutoWhiteBalance(cameraSelection, true);
    CAMU_SetTrimming(PORT_CAM1, false);

    result = CAMU_GetMaxBytes(&cameraTransferSize, CAMERA_WIDTH, CAMERA_HEIGHT);
    if (R_FAILED(result)) {
        printf("Camera buffer size failed.\n");
        return -1;
    }

    result = CAMU_SetTransferBytes(
        PORT_CAM1, cameraTransferSize, CAMERA_WIDTH, CAMERA_HEIGHT);
    if (R_FAILED(result)) {
        printf("Camera transfer setup failed.\n");
        return -1;
    }

    result = CAMU_Activate(cameraSelection);
    if (R_FAILED(result)) {
        printf("Camera activation failed.\n");
        return -1;
    }

    camActivated = 1;

    result = CAMU_GetBufferErrorInterruptEvent(&cameraErrorEvent, PORT_CAM1);
    if (R_FAILED(result)) {
        printf("Camera error event failed.\n");
        return -1;
    }

    result = CAMU_ClearBuffer(PORT_CAM1);
    if (R_FAILED(result)) {
        printf("Camera buffer clear failed.\n");
        return -1;
    }

    result = CAMU_StartCapture(PORT_CAM1);
    if (R_FAILED(result)) {
        printf("Camera capture failed.\n");
        return -1;
    }

    camCapturing = 1;
    printf("Camera ready!\n");
    return 0;
}

static int initialize_camera(void)
{
    printf("Initializing camera service...\n");

    Result result = camInit();
    if (R_FAILED(result)) {
        printf("camInit failed: %08lX\n", (unsigned long)result);
        return -1;
    }

    camInitialized = 1;
    return configure_camera();
}

// --------------------------------------------------
// CAMERA SWITCHING
// --------------------------------------------------

static int switch_camera(void)
{
    printf("\nSwitching camera...\n");

    if (camCapturing) {
        CAMU_StopCapture(PORT_CAM1);
        camCapturing = 0;
    }

    if (cameraReceiveEvent != 0) {
        svcCloseHandle(cameraReceiveEvent);
        cameraReceiveEvent = 0;
    }

    if (cameraErrorEvent != 0) {
        svcCloseHandle(cameraErrorEvent);
        cameraErrorEvent = 0;
    }

    if (camActivated) {
        CAMU_Activate(SELECT_NONE);
        camActivated = 0;
    }

    currentCamera = currentCamera == CAMERA_BACK ? CAMERA_FRONT : CAMERA_BACK;

    if (configure_camera() < 0) {
        printf("Camera switch failed!\n");
        return -1;
    }

    printf("Active camera: %s\n",
        currentCamera == CAMERA_FRONT ? "FRONT" : "BACK");
    return 0;
}

// --------------------------------------------------
// CLEANUP
// --------------------------------------------------

static void cleanup_camera(void)
{
    if (camCapturing) {
        CAMU_StopCapture(PORT_CAM1);
        camCapturing = 0;
    }

    if (cameraReceiveEvent != 0) {
        svcCloseHandle(cameraReceiveEvent);
        cameraReceiveEvent = 0;
    }

    if (cameraErrorEvent != 0) {
        svcCloseHandle(cameraErrorEvent);
        cameraErrorEvent = 0;
    }

    if (camActivated) {
        CAMU_Activate(SELECT_NONE);
        camActivated = 0;
    }

    if (camInitialized) {
        camExit();
        camInitialized = 0;
    }
}

static void cleanup(void)
{
    cleanup_camera();

    if (acInitialized) {
        acExit();
        acInitialized = 0;
    }

    if (connection >= 0) {
        close(connection);
        connection = -1;
    }

    if (socInitialized) {
        socExit();
        socInitialized = 0;
    }

    if (socBuffer != NULL) {
        free(socBuffer);
        socBuffer = NULL;
    }

    for (int i = 0; i < FRAME_BUFFER_COUNT; i++) {
        free(frameSlots[i].data);
        frameSlots[i].data = NULL;
    }

    gfxExit();
}

// --------------------------------------------------
// MAIN
// --------------------------------------------------

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    Result result = acInit();
    if (R_FAILED(result)) {
        return 1;
    }
    acInitialized = 1;

    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);

    printf("VIEWMORPH\n");
    printf("Producer-consumer stream\n\n");

    printf("Initializing network...\n");

    socBuffer = memalign(SOC_ALIGN, SOC_BUFFER_SIZE);
    if (socBuffer == NULL) {
        printf("Network allocation failed.\n");
        goto shutdown;
    }

    result = socInit(socBuffer, SOC_BUFFER_SIZE);
    if (R_FAILED(result)) {
        printf("Network initialization failed.\n");
        goto shutdown;
    }
    socInitialized = 1;

    printf("Network ready!\n\n");

    if (connect_to_mac() < 0) {
        goto shutdown;
    }

    currentCamera = CAMERA_BACK;
    if (initialize_camera() < 0) {
        goto shutdown;
    }

    u16 *cameraFrame = (u16 *)malloc(CAMERA_FRAME_SIZE);
    if (cameraFrame == NULL) {
        printf("Camera frame allocation failed.\n");
        goto shutdown;
    }

    for (int i = 0; i < FRAME_BUFFER_COUNT; i++) {
        frameSlots[i].data = (u8 *)malloc(STREAM_FRAME_SIZE);
        frameSlots[i].state = SLOT_FREE;

        if (frameSlots[i].data == NULL) {
            printf("Stream buffer allocation failed.\n");
            free(cameraFrame);
            goto shutdown;
        }
    }

    LightLock_Init(&queueLock);
    running = 1;
    networkFailed = 0;

    networkThread = threadCreate(
        network_thread_main,
        NULL,
        NETWORK_THREAD_STACK,
        NETWORK_THREAD_PRIORITY,
        -2,
        false
    );

    if (networkThread == NULL) {
        printf("Could not create network thread.\n");
        free(cameraFrame);
        goto shutdown;
    }

    int capturedCount = 0;
    int queuedCount = 0;
    int droppedCount = 0;

    consoleClear();
    printf("VIEWMORPH STREAMING\n\n");
    printf("Camera: BACK\n\n");
    printf("X     - Switch camera\n");
    printf("START - Exit\n\n");
    printf("Local: 400 x 240\n");
    printf("Network: 200 x 120\n");
    printf("Network runs on worker thread.\n");

    while (aptMainLoop() && running) {
        hidScanInput();
        u32 keys = hidKeysDown();

        if (keys & KEY_START) {
            break;
        }

        if (keys & KEY_X) {
            if (switch_camera() < 0) {
                break;
            }

            consoleClear();
            printf("VIEWMORPH STREAMING\n\n");
            printf("Camera: %s\n\n",
                currentCamera == CAMERA_FRONT ? "FRONT" : "BACK");
            printf("X     - Switch camera\n");
            printf("START - Exit\n\n");
            printf("Local: 400 x 240\n");
            printf("Network: 200 x 120\n");
            continue;
        }

        if (cameraReceiveEvent == 0) {
            result = CAMU_SetReceiving(
                &cameraReceiveEvent,
                cameraFrame,
                PORT_CAM1,
                CAMERA_FRAME_SIZE,
                (s16)cameraTransferSize
            );

            if (R_FAILED(result)) {
                printf("Camera receive failed.\n");
                break;
            }
        }

        Handle events[2] = { cameraErrorEvent, cameraReceiveEvent };
        s32 eventIndex = -1;

        result = svcWaitSynchronizationN(
            &eventIndex, events, 2, false, WAIT_TIMEOUT);

        if (R_FAILED(result)) {
            printf("Camera wait failed: %08lX\n", (unsigned long)result);
            break;
        }

        if (eventIndex == 0) {
            if (cameraReceiveEvent != 0) {
                svcCloseHandle(cameraReceiveEvent);
                cameraReceiveEvent = 0;
            }

            CAMU_StopCapture(PORT_CAM1);
            CAMU_ClearBuffer(PORT_CAM1);

            result = CAMU_StartCapture(PORT_CAM1);
            if (R_FAILED(result)) {
                printf("Camera restart failed.\n");
                break;
            }
            continue;
        }

        if (eventIndex != 1) {
            continue;
        }

        svcCloseHandle(cameraReceiveEvent);
        cameraReceiveEvent = 0;

        capturedCount++;

        // Rendering remains on the main thread.
        draw_camera_preview(cameraFrame);

        // Reserve a free queue slot. If all buffers are occupied,
        // drop this frame instead of blocking camera capture.
        int slot = reserve_frame_slot();

        if (slot < 0) {
            droppedCount++;
        } else {
            downsample_frame(cameraFrame, (u16 *)frameSlots[slot].data);
            publish_frame_slot(slot);
            queuedCount++;
        }

        if (capturedCount % 30 == 0) {
            printf(
                "\x1b[12;0HCaptured: %d  Queued: %d  Dropped: %d",
                capturedCount, queuedCount, droppedCount
            );
        }

        if (networkFailed) {
            printf("\nNetwork transmission failed.\n");
            break;
        }
    }

    free(cameraFrame);

    // Stop producing, then let the network worker finish queued frames.
    running = 0;

    if (networkThread != NULL) {
        threadJoin(networkThread, U64_MAX);
        threadFree(networkThread);
        networkThread = NULL;
    }

    printf("\nStreaming stopped.\n");

shutdown:
    running = 0;

    if (networkThread != NULL) {
        threadJoin(networkThread, U64_MAX);
        threadFree(networkThread);
        networkThread = NULL;
    }

    printf("Cleaning up...\n");
    cleanup();
    return 0;
}
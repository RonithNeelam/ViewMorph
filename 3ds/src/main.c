
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <errno.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#define MAC_IP "10.1.10.50"
#define MAC_PORT 5001

#define WIDTH 400
#define HEIGHT 240
#define FRAME_SIZE (WIDTH * HEIGHT * 2)

#define SOC_ALIGN 0x1000
#define SOC_BUFFER_SIZE 0x100000

#define WAIT_TIMEOUT 1000000000ULL
#define FRAME_SKIP 3

static u32 *socBuffer = NULL;
static int connection = -1;

static int socInitialized = 0;
static int acInitialized = 0;
static int camInitialized = 0;
static int camActivated = 0;
static int camCapturing = 0;

static Handle cameraErrorEvent = 0;
static Handle cameraReceiveEvent = 0;

static void cleanup(void)
{
    if (camCapturing) {
        CAMU_StopCapture(PORT_CAM1);
    }

    if (cameraReceiveEvent != 0) {
        svcCloseHandle(cameraReceiveEvent);
    }

    if (cameraErrorEvent != 0) {
        svcCloseHandle(cameraErrorEvent);
    }

    if (camActivated) {
        CAMU_Activate(SELECT_NONE);
    }

    if (camInitialized) {
        camExit();
    }

    if (acInitialized) {
        acExit();
    }

    if (connection >= 0) {
        close(connection);
    }

    if (socInitialized) {
        socExit();
    }

    if (socBuffer != NULL) {
        free(socBuffer);
    }

    gfxExit();
}

static int send_all(
    int sock,
    const void *data,
    size_t size
)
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
        size -= sent;
    }

    return 0;
}

static int connect_to_mac(void)
{
    struct sockaddr_in server;

    connection = socket(
        AF_INET,
        SOCK_STREAM,
        IPPROTO_IP
    );

    if (connection < 0) {
        printf("Socket creation failed: %d\n", errno);
        return -1;
    }

    memset(&server, 0, sizeof(server));

    server.sin_family = AF_INET;
    server.sin_port = htons(MAC_PORT);

    if (inet_aton(MAC_IP, &server.sin_addr) == 0) {
        printf("Invalid Mac IP address.\n");
        return -1;
    }

    printf("Connecting to %s...\n", MAC_IP);

    if (connect(
        connection,
        (struct sockaddr *)&server,
        sizeof(server)
    ) < 0) {
        printf("Connection failed: %d\n", errno);
        return -1;
    }

    printf("Connected to Mac!\n");

    return 0;
}

static int send_frame(const u8 *frame)
{
    u32 header = htonl(FRAME_SIZE);

    if (send_all(
        connection,
        &header,
        sizeof(header)
    ) < 0) {
        return -1;
    }

    if (send_all(
        connection,
        frame,
        FRAME_SIZE
    ) < 0) {
        return -1;
    }

    return 0;
}

static int initialize_camera(void)
{
    Result result;

    printf("Initializing camera...\n");

    result = camInit();

    if (R_FAILED(result)) {
        printf("camInit failed: %08lX\n",
               (unsigned long)result);
        return -1;
    }

    camInitialized = 1;

    result = CAMU_SetSize(
        SELECT_OUT1_OUT2,
        SIZE_CTR_TOP_LCD,
        CONTEXT_A
    );

    if (R_FAILED(result)) {
        printf("Camera size configuration failed.\n");
        return -1;
    }

    result = CAMU_SetOutputFormat(
        SELECT_OUT1_OUT2,
        OUTPUT_RGB_565,
        CONTEXT_A
    );

    if (R_FAILED(result)) {
        printf("Camera format configuration failed.\n");
        return -1;
    }

    CAMU_SetFrameRate(
        SELECT_OUT1_OUT2,
        FRAME_RATE_30
    );

    CAMU_SetNoiseFilter(
        SELECT_OUT1_OUT2,
        true
    );

    CAMU_SetAutoExposure(
        SELECT_OUT1_OUT2,
        true
    );

    CAMU_SetAutoWhiteBalance(
        SELECT_OUT1_OUT2,
        true
    );

    CAMU_SetTrimming(
        PORT_CAM1,
        false
    );

    u32 transferSize = 0;

    result = CAMU_GetMaxBytes(
        &transferSize,
        WIDTH,
        HEIGHT
    );

    if (R_FAILED(result)) {
        printf("CAMU_GetMaxBytes failed.\n");
        return -1;
    }

    result = CAMU_SetTransferBytes(
        PORT_CAM1,
        transferSize,
        WIDTH,
        HEIGHT
    );

    if (R_FAILED(result)) {
        printf("CAMU_SetTransferBytes failed.\n");
        return -1;
    }

    result = CAMU_Activate(SELECT_OUT1_OUT2);

    if (R_FAILED(result)) {
        printf("CAMU_Activate failed.\n");
        return -1;
    }

    camActivated = 1;

    result = CAMU_GetBufferErrorInterruptEvent(
        &cameraErrorEvent,
        PORT_CAM1
    );

    if (R_FAILED(result)) {
        printf("Camera error event failed.\n");
        return -1;
    }

    result = CAMU_ClearBuffer(PORT_CAM1);

    if (R_FAILED(result)) {
        printf("CAMU_ClearBuffer failed.\n");
        return -1;
    }

    result = CAMU_StartCapture(PORT_CAM1);

    if (R_FAILED(result)) {
        printf("CAMU_StartCapture failed.\n");
        return -1;
    }

    camCapturing = 1;

    printf("Camera initialized!\n");

    return (int)transferSize;
}

int main(int argc, char *argv[])
{
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);

    printf("VIEWMORPH\n");
    printf("Live Camera Stream\n\n");

    acInit();
    acInitialized = 1;

    printf("Initializing network...\n");

    socBuffer = memalign(
        SOC_ALIGN,
        SOC_BUFFER_SIZE
    );

    if (socBuffer == NULL) {
        printf("Network memory allocation failed.\n");
        goto shutdown;
    }

    Result result = socInit(
        socBuffer,
        SOC_BUFFER_SIZE
    );

    if (R_FAILED(result)) {
        printf("socInit failed: %08lX\n",
               (unsigned long)result);
        goto shutdown;
    }

    socInitialized = 1;

    printf("Network initialized!\n\n");

    if (connect_to_mac() < 0) {
        goto shutdown;
    }

    printf("\n");

    int transferSize = initialize_camera();

    if (transferSize < 0) {
        goto shutdown;
    }

    u8 *frame = malloc(FRAME_SIZE);

    if (frame == NULL) {
        printf("Frame allocation failed.\n");
        goto shutdown;
    }

    printf("\n");
    printf("Streaming to Mac...\n");
    printf("Resolution: %d x %d\n", WIDTH, HEIGHT);
    printf("Press START to stop.\n\n");

    int frameCount = 0;
    int sentCount = 0;
    int running = 1;

    while (aptMainLoop() && running) {

        hidScanInput();

        if (hidKeysDown() & KEY_START) {
            break;
        }

        if (cameraReceiveEvent == 0) {

            result = CAMU_SetReceiving(
                &cameraReceiveEvent,
                frame,
                PORT_CAM1,
                FRAME_SIZE,
                (s16)transferSize
            );

            if (R_FAILED(result)) {
                printf("CAMU_SetReceiving failed.\n");
                break;
            }
        }

        Handle events[2] = {
            cameraErrorEvent,
            cameraReceiveEvent
        };

        s32 eventIndex = -1;

        result = svcWaitSynchronizationN(
            &eventIndex,
            events,
            2,
            false,
            WAIT_TIMEOUT
        );

        if (R_FAILED(result)) {
            printf("Camera synchronization failed: %08lX\n",
                   (unsigned long)result);
            break;
        }

        if (eventIndex == 0) {

            if (cameraReceiveEvent != 0) {
                svcCloseHandle(cameraReceiveEvent);
                cameraReceiveEvent = 0;
            }

            printf("Camera interrupted. Restarting...\n");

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

        frameCount++;

        if (frameCount % FRAME_SKIP != 0) {
            continue;
        }

        if (send_frame(frame) < 0) {
            printf("Frame transmission failed: %d\n", errno);
            running = 0;
            break;
        }

        sentCount++;

        if (sentCount % 10 == 0) {
            printf("Frames sent: %d\n", sentCount);
        }
    }

    free(frame);

    printf("\nStreaming stopped.\n");

shutdown:

    printf("Cleaning up...\n");

    cleanup();

    return 0;
}

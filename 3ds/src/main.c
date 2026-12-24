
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
#include <unistd.h>

// Mac connection
#define MAC_IP "10.1.10.50"
#define MAC_PORT 5001

// Full camera resolution
#define CAMERA_WIDTH 400
#define CAMERA_HEIGHT 240
#define CAMERA_FRAME_SIZE (CAMERA_WIDTH * CAMERA_HEIGHT * 2)

// Lower network resolution
#define STREAM_WIDTH 200
#define STREAM_HEIGHT 120
#define STREAM_FRAME_SIZE (STREAM_WIDTH * STREAM_HEIGHT * 2)

// Network configuration
#define SOC_ALIGN 0x1000
#define SOC_BUFFER_SIZE 0x100000

#define WAIT_TIMEOUT 1000000000ULL

// Network resources
static u32 *socBuffer = NULL;
static int connection = -1;
static int socInitialized = 0;

// Camera resources
static int acInitialized = 0;
static int camInitialized = 0;
static int camActivated = 0;
static int camCapturing = 0;

static Handle cameraErrorEvent = 0;
static Handle cameraReceiveEvent = 0;


// --------------------------------------------------
// CLEANUP
// --------------------------------------------------

static void cleanup(void)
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

    gfxExit();
}


// --------------------------------------------------
// NETWORK
// --------------------------------------------------

static int send_all(
    int sock,
    const void *data,
    size_t size
)
{
    const u8 *buffer = (const u8 *)data;

    while (size > 0) {

        ssize_t sent = send(
            sock,
            buffer,
            size,
            0
        );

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
        printf("Socket error: %d\n", errno);
        return -1;
    }

    memset(&server, 0, sizeof(server));

    server.sin_family = AF_INET;
    server.sin_port = htons(MAC_PORT);

    if (inet_aton(MAC_IP, &server.sin_addr) == 0) {
        printf("Invalid Mac IP.\n");
        return -1;
    }

    printf("Connecting to Mac...\n");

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


// --------------------------------------------------
// FRAME TRANSMISSION
// --------------------------------------------------

static int send_frame(const u8 *frame)
{
    u32 header = htonl(STREAM_FRAME_SIZE);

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
        STREAM_FRAME_SIZE
    ) < 0) {
        return -1;
    }

    return 0;
}


// --------------------------------------------------
// FRAME DOWNSAMPLING
// --------------------------------------------------

static void downsample_frame(
    const u16 *source,
    u16 *destination
)
{
    for (int y = 0; y < STREAM_HEIGHT; y++) {

        for (int x = 0; x < STREAM_WIDTH; x++) {

            int sourceIndex =
                (y * 2) * CAMERA_WIDTH + (x * 2);

            int destinationIndex =
                y * STREAM_WIDTH + x;

            destination[destinationIndex] =
                source[sourceIndex];
        }
    }
}


// --------------------------------------------------
// 3DS CAMERA PREVIEW
// --------------------------------------------------

static void draw_camera_preview(const u16 *image)
{
    u8 *framebuffer = gfxGetFramebuffer(
        GFX_TOP,
        GFX_LEFT,
        NULL,
        NULL
    );

    for (int y = 0; y < CAMERA_HEIGHT; y++) {

        for (int x = 0; x < CAMERA_WIDTH; x++) {

            int screenY = CAMERA_HEIGHT - 1 - y;

            u32 screenIndex =
                (screenY + x * CAMERA_HEIGHT) * 3;

            u16 pixel = image[
                y * CAMERA_WIDTH + x
            ];

            // Preserve the working camera color mapping.
            u8 red = (pixel & 0x1F) << 3;

            u8 green =
                ((pixel >> 5) & 0x3F) << 2;

            u8 blue =
                ((pixel >> 11) & 0x1F) << 3;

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
        printf("Camera size failed.\n");
        return -1;
    }

    result = CAMU_SetOutputFormat(
        SELECT_OUT1_OUT2,
        OUTPUT_RGB_565,
        CONTEXT_A
    );

    if (R_FAILED(result)) {
        printf("Camera format failed.\n");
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
        CAMERA_WIDTH,
        CAMERA_HEIGHT
    );

    if (R_FAILED(result)) {
        printf("Camera buffer size failed.\n");
        return -1;
    }

    result = CAMU_SetTransferBytes(
        PORT_CAM1,
        transferSize,
        CAMERA_WIDTH,
        CAMERA_HEIGHT
    );

    if (R_FAILED(result)) {
        printf("Camera transfer setup failed.\n");
        return -1;
    }

    result = CAMU_Activate(SELECT_OUT1_OUT2);

    if (R_FAILED(result)) {
        printf("Camera activation failed.\n");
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

    return (int)transferSize;
}


// --------------------------------------------------
// MAIN
// --------------------------------------------------

int main(int argc, char *argv[])
{
    acInit();
    acInitialized = 1;

    gfxInitDefault();

    consoleInit(GFX_BOTTOM, NULL);

    // Double buffering prevents screen tearing.
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, false);

    printf("VIEWMORPH\n");
    printf("Live Camera Stream\n\n");

    // Initialize networking.
    printf("Initializing network...\n");

    socBuffer = memalign(
        SOC_ALIGN,
        SOC_BUFFER_SIZE
    );

    if (socBuffer == NULL) {
        printf("Network allocation failed.\n");
        goto shutdown;
    }

    Result result = socInit(
        socBuffer,
        SOC_BUFFER_SIZE
    );

    if (R_FAILED(result)) {
        printf("Network initialization failed.\n");
        goto shutdown;
    }

    socInitialized = 1;

    printf("Network ready!\n\n");

    // Connect to Mac.
    if (connect_to_mac() < 0) {
        goto shutdown;
    }

    printf("\n");

    // Initialize camera.
    int transferSize = initialize_camera();

    if (transferSize < 0) {
        goto shutdown;
    }

    // Allocate full-resolution camera buffer.
    u16 *cameraFrame = malloc(
        CAMERA_FRAME_SIZE
    );

    // Allocate smaller network buffer.
    u16 *streamFrame = malloc(
        STREAM_FRAME_SIZE
    );

    if (cameraFrame == NULL || streamFrame == NULL) {
        printf("Frame allocation failed.\n");

        free(cameraFrame);
        free(streamFrame);

        goto shutdown;
    }

    printf("\n");
    printf("VIEWMORPH STREAMING\n");
    printf("Local: 400 x 240\n");
    printf("Network: 200 x 120\n");
    printf("Press START to stop.\n\n");

    int frameCount = 0;
    int sentCount = 0;
    int running = 1;

    // Main camera loop.
    while (aptMainLoop() && running) {

        hidScanInput();

        if (hidKeysDown() & KEY_START) {
            break;
        }

        // Request the next camera frame.
        if (cameraReceiveEvent == 0) {

            result = CAMU_SetReceiving(
                &cameraReceiveEvent,
                cameraFrame,
                PORT_CAM1,
                CAMERA_FRAME_SIZE,
                (s16)transferSize
            );

            if (R_FAILED(result)) {
                printf("Camera receive failed.\n");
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
            printf("Camera wait failed: %08lX\n",
                   (unsigned long)result);
            break;
        }

        // Camera buffer interruption.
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

        // A camera frame is ready.
        if (eventIndex != 1) {
            continue;
        }

        svcCloseHandle(cameraReceiveEvent);
        cameraReceiveEvent = 0;

        frameCount++;

        // Display full-resolution image locally.
        draw_camera_preview(cameraFrame);

        // Downsample for network transmission.
        downsample_frame(
            cameraFrame,
            streamFrame
        );

        // Send every captured frame.
        if (send_frame((const u8 *)streamFrame) < 0) {
            printf("Transmission failed: %d\n", errno);
            break;
        }

        sentCount++;

        if (sentCount % 30 == 0) {
            printf(
                "Frames captured: %d | Sent: %d\n",
                frameCount,
                sentCount
            );
        }
    }

    free(cameraFrame);
    free(streamFrame);

    printf("\nStreaming stopped.\n");

shutdown:

    printf("Cleaning up...\n");

    cleanup();

    return 0;
}


import socket
import struct
import threading
import queue
import time

import cv2

from vision.detector import ObjectDetector
from vision.preprocessor import decode_rgb565
from vision.models import Frame
from vision.config import (
    FRAME_CONFIG,
    PIPELINE_CONFIG
)

from vision.measurements import PipelineMeasurements


HOST = "0.0.0.0"
PORT = 5001

# Automatic discovery (must match main.c).
DISCOVERY_PORT = 5002
DISCOVERY_REQUEST = b"VIEWMORPH_DISCOVER"
DISCOVERY_REPLY = b"VIEWMORPH_HERE"

WIDTH = FRAME_CONFIG.width
HEIGHT = FRAME_CONFIG.height
FRAME_SIZE = WIDTH * HEIGHT * 2

DISPLAY_WIDTH = FRAME_CONFIG.display_width
DISPLAY_HEIGHT = FRAME_CONFIG.display_height


stop_event = threading.Event()

# One pending frame for YOLO.
inference_queue = queue.Queue(
    maxsize=PIPELINE_CONFIG.inference_queue_size
)

# Shared state for the display and detector.
state_lock = threading.Lock()

latest_frame = None
latest_detections = []

detector = None

measurements = PipelineMeasurements()

frame_counter = 0


def discovery_worker():
    """Answer the 3DS when it searches the network for this Mac."""

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((HOST, DISCOVERY_PORT))

        while not stop_event.is_set():
            try:
                message, address = sock.recvfrom(64)

                if message == DISCOVERY_REQUEST:
                    sock.sendto(DISCOVERY_REPLY, address)

            except OSError as error:
                print("Discovery error:", error)
                time.sleep(1)


def receive_exactly(connection, size):
    data = bytearray()

    while len(data) < size:
        chunk = connection.recv(size - len(data))

        if not chunk:
            return None

        data.extend(chunk)

    return data


def publish_frame(frame):
    global latest_frame

    with state_lock:
        latest_frame = frame.image.copy()

    # Replace old pending inference frames.
    try:
        inference_queue.put_nowait(frame)

    except queue.Full:
        try:
            inference_queue.get_nowait()
        except queue.Empty:
            pass

        try:
            inference_queue.put_nowait(frame)
        except queue.Full:
            pass


def receiver_worker(connection):
    received_count = 0
    fps_frames = 0
    fps_start = time.perf_counter()

    global frame_counter

    try:
        while not stop_event.is_set():

            header = receive_exactly(connection, 4)

            if header is None:
                break

            frame_size = struct.unpack("!I", header)[0]

            if frame_size != FRAME_SIZE:
                print("Unexpected frame size:", frame_size)
                break

            frame_data = receive_exactly(
                connection,
                frame_size
            )

            if frame_data is None:
                break

            frame_counter += 1
            decode_start = time.perf_counter()

            decoded_image = decode_rgb565(
                frame_data,
                WIDTH,
                HEIGHT
            )

            decode_time = time.perf_counter() - decode_start

            measurements.record("Frame Decoding", decode_time)

            frame = Frame(
                frame_id=frame_counter,
                timestamp=time.perf_counter(),
                image=decoded_image
            )

            publish_frame(frame)

            received_count += 1
            fps_frames += 1

            elapsed = time.perf_counter() - fps_start

            if elapsed >= PIPELINE_CONFIG.fps_report_interval:
                fps = fps_frames / elapsed

                print(
                    f"Detection FPS: {fps:.2f} | "
                    f"Total processed: {received_count}"
                )

                print(measurements.format_report())

                fps_frames = 0
                fps_start = time.perf_counter()

            if frame_counter % 30 == 0:
                print(
                    f"Frame ID: {frame.frame_id} | "
                    f"Timestamp: {frame.timestamp:.3f}"
                )

    except (ConnectionError, OSError) as error:
        if not stop_event.is_set():
            print("Receiver error:", error)

    finally:
        stop_event.set()


def detector_worker():
    global latest_detections

    processed = 0
    fps_start = time.perf_counter()
    fps_frames = 0

    while not stop_event.is_set():

        try:
            frame = inference_queue.get(timeout=0.1)

        except queue.Empty:
            continue

        inference_start = time.perf_counter()

        detections = detector.detect(frame.image)

        inference_time = time.perf_counter() - inference_start

        measurements.record("YOLO Inference", inference_time)
        
        with state_lock:
            latest_detections = detections

        processed += 1
        fps_frames += 1

        elapsed = time.perf_counter() - fps_start

        if elapsed >= PIPELINE_CONFIG.fps_report_interval:
            fps = fps_frames / elapsed

            print(
                f"Detection FPS: {fps:.2f} | "
                f"Total processed: {processed}"
            )

            fps_frames = 0
            fps_start = time.perf_counter()


def draw_detections(frame, detections):
    for detection in detections:

        x1, y1, x2, y2 = detection.bbox

        label = detection.label
        confidence = detection.confidence

        # Scale coordinates to display resolution.
        x1 = int(x1 * DISPLAY_WIDTH / WIDTH)
        x2 = int(x2 * DISPLAY_WIDTH / WIDTH)

        y1 = int(y1 * DISPLAY_HEIGHT / HEIGHT)
        y2 = int(y2 * DISPLAY_HEIGHT / HEIGHT)

        cv2.rectangle(
            frame,
            (x1, y1),
            (x2, y2),
            (0, 255, 0),
            2
        )

        text = f"{label} {confidence:.2f}"

        cv2.putText(
            frame,
            text,
            (x1, max(y1 - 8, 15)),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.45,
            (0, 255, 0),
            1
        )

    return frame


def display_loop():
    display_frames = 0
    fps_start = time.perf_counter()
    display_fps = 0

    while not stop_event.is_set():

        with state_lock:
            frame = (
                latest_frame.copy()
                if latest_frame is not None
                else None
            )

            detections = list(latest_detections)

        if frame is not None:

            display_start = time.perf_counter()

            display_frame = cv2.resize(
                frame,
                (DISPLAY_WIDTH, DISPLAY_HEIGHT),
                interpolation=cv2.INTER_NEAREST
            )

            display_frame = draw_detections(
                display_frame,
                detections
            )

            display_time = time.perf_counter() - display_start

            measurements.record("Display Preparation", display_time)

            display_frames += 1
            elapsed = time.perf_counter() - fps_start

            if elapsed >= 1.0:
                display_fps = display_frames / elapsed
                display_frames = 0
                fps_start = time.perf_counter()

            cv2.putText(
                display_frame,
                f"Display FPS: {display_fps:.1f}",
                (10, 20),
                cv2.FONT_HERSHEY_SIMPLEX,
                0.5,
                (255, 255, 255),
                1
            )

            cv2.imshow(
                "ViewMorph - Object Detection",
                display_frame
            )

        if cv2.waitKey(1) & 0xFF == ord("q"):
            stop_event.set()
            break


def main():
    global detector

    print("Initializing ViewMorph...")

    detector = ObjectDetector()

    server = socket.socket(
        socket.AF_INET,
        socket.SOCK_STREAM
    )

    server.setsockopt(
        socket.SOL_SOCKET,
        socket.SO_REUSEADDR,
        1
    )

    server.bind((HOST, PORT))
    server.listen(1)

    # Daemon thread: it must not keep the program open on exit.
    threading.Thread(
        target=discovery_worker,
        name="discovery",
        daemon=True
    ).start()

    print(f"Listening on port {PORT}...")
    print("Waiting for Nintendo 3DS...")

    connection = None
    threads = []

    try:
        connection, address = server.accept()

        print("Connected to:", address)

        receiver = threading.Thread(
            target=receiver_worker,
            args=(connection,),
            name="frame-receiver"
        )

        detector_thread = threading.Thread(
            target=detector_worker,
            name="yolo-detector"
        )

        receiver.start()
        detector_thread.start()

        threads = [receiver, detector_thread]

        display_loop()

    except KeyboardInterrupt:
        print("\nStopping ViewMorph...")

    finally:
        stop_event.set()

        if connection is not None:
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

            connection.close()

        for thread in threads:
            thread.join(timeout=3.0)

        server.close()
        cv2.destroyAllWindows()

        print("ViewMorph stopped.")


if __name__ == "__main__":
    main()

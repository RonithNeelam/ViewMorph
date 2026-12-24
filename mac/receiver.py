import socket
import struct
import threading
import queue
import time

import cv2
import numpy as np

HOST = "0.0.0.0"
PORT = 5001

WIDTH = 200
HEIGHT = 120
FRAME_SIZE = WIDTH * HEIGHT * 2

DISPLAY_WIDTH = 400
DISPLAY_HEIGHT = 240

# A one-frame queue deliberately favors freshness over preserving old frames.
# If display is slower than reception, the newest frame replaces the old one.
display_queue = queue.Queue(maxsize=1)

stop_event = threading.Event()


def receive_exactly(connection, size):
    data = bytearray()

    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            return None
        data.extend(chunk)

    return data


def decode_frame(data):
    pixels = np.frombuffer(data, dtype="<u2")
    pixels = pixels.reshape((HEIGHT, WIDTH))

    red = (pixels & 0x1F).astype(np.uint8)
    green = ((pixels >> 5) & 0x3F).astype(np.uint8)
    blue = ((pixels >> 11) & 0x1F).astype(np.uint8)

    red = (red << 3) | (red >> 2)
    green = (green << 2) | (green >> 4)
    blue = (blue << 3) | (blue >> 2)

    return np.dstack((red, green, blue))


def publish_latest_frame(frame):
    """Keep only the newest frame; never let display backlog grow."""
    try:
        display_queue.put_nowait(frame)
    except queue.Full:
        try:
            display_queue.get_nowait()
        except queue.Empty:
            pass

        try:
            display_queue.put_nowait(frame)
        except queue.Full:
            pass


def receiver_worker(connection):
    received_count = 0
    fps_frames = 0
    fps_start = time.perf_counter()

    try:
        while not stop_event.is_set():
            header = receive_exactly(connection, 4)
            if header is None:
                break

            frame_size = struct.unpack("!I", header)[0]
            if frame_size != FRAME_SIZE:
                print(f"Unexpected frame size: {frame_size}")
                break

            frame_data = receive_exactly(connection, frame_size)
            if frame_data is None:
                break

            frame = decode_frame(frame_data)
            publish_latest_frame(frame)

            received_count += 1
            fps_frames += 1

            elapsed = time.perf_counter() - fps_start
            if elapsed >= 2.0:
                fps = fps_frames / elapsed
                print(
                    f"Receiving FPS: {fps:.2f} | "
                    f"Total frames: {received_count}"
                )
                fps_frames = 0
                fps_start = time.perf_counter()

    except (ConnectionError, OSError) as error:
        if not stop_event.is_set():
            print("Receiver connection error:", error)

    finally:
        stop_event.set()


def main():
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((HOST, PORT))
    server.listen(1)

    print(f"Listening on port {PORT}...")
    print("Waiting for Nintendo 3DS connection...")

    try:
        while True:
            connection, address = server.accept()
            print(f"Connected to: {address}")

            stop_event.clear()

            worker = threading.Thread(
                target=receiver_worker,
                args=(connection,),
                name="frame-receiver",
                daemon=True,
            )
            worker.start()

            try:
                while worker.is_alive() and not stop_event.is_set():
                    try:
                        frame = display_queue.get(timeout=0.05)
                    except queue.Empty:
                        if cv2.waitKey(1) & 0xFF == ord("q"):
                            stop_event.set()
                            break
                        continue

                    display_frame = cv2.resize(
                        frame,
                        (DISPLAY_WIDTH, DISPLAY_HEIGHT),
                        interpolation=cv2.INTER_NEAREST,
                    )

                    cv2.imshow("ViewMorph - Live Camera", display_frame)

                    if cv2.waitKey(1) & 0xFF == ord("q"):
                        stop_event.set()
                        break

            finally:
                stop_event.set()
                try:
                    connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                connection.close()
                worker.join(timeout=2.0)
                print("3DS disconnected.")

    except KeyboardInterrupt:
        print("\nStopping receiver.")

    finally:
        stop_event.set()
        server.close()
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()

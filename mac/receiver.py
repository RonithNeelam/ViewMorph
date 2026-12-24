
import socket
import struct
import cv2
import numpy as np

HOST = "0.0.0.0"
PORT = 5001

WIDTH = 200
HEIGHT = 120
FRAME_SIZE = WIDTH * HEIGHT * 2

DISPLAY_WIDTH = 400
DISPLAY_HEIGHT = 240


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


def main():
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

    print(f"Listening on port {PORT}...")
    print("Waiting for Nintendo 3DS connection...")

    try:
        while True:

            connection, address = server.accept()

            print(f"Connected to: {address}")

            frame_count = 0

            try:
                while True:

                    header = receive_exactly(
                        connection,
                        4
                    )

                    if header is None:
                        break

                    frame_size = struct.unpack(
                        "!I",
                        header
                    )[0]

                    if frame_size != FRAME_SIZE:
                        print(
                            "Unexpected frame size:",
                            frame_size
                        )
                        break

                    frame_data = receive_exactly(
                        connection,
                        frame_size
                    )

                    if frame_data is None:
                        break

                    frame = decode_frame(frame_data)

                    # Enlarge the preview for easier viewing.
                    display_frame = cv2.resize(
                        frame,
                        (DISPLAY_WIDTH, DISPLAY_HEIGHT),
                        interpolation=cv2.INTER_NEAREST
                    )

                    cv2.imshow(
                        "ViewMorph - Live Camera",
                        display_frame
                    )

                    frame_count += 1

                    if frame_count % 30 == 0:
                        print(
                            f"Frames received: {frame_count}"
                        )

                    if cv2.waitKey(1) & 0xFF == ord("q"):
                        return

            except ConnectionError as error:
                print("Connection error:", error)

            finally:
                connection.close()
                print("3DS disconnected.")

    except KeyboardInterrupt:
        print("\nStopping receiver.")

    finally:
        server.close()
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()


import numpy as np


def decode_rgb565(data, width, height):
    pixels = np.frombuffer(data, dtype="<u2")
    pixels = pixels.reshape((height, width))

    red = (pixels & 0x1F).astype(np.uint8)
    green = ((pixels >> 5) & 0x3F).astype(np.uint8)
    blue = ((pixels >> 11) & 0x1F).astype(np.uint8)

    red = (red << 3) | (red >> 2)
    green = (green << 2) | (green >> 4)
    blue = (blue << 3) | (blue >> 2)

    return np.dstack((red, green, blue))

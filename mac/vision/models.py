from dataclasses import dataclass
from typing import Tuple
import numpy as np


@dataclass
class Detection:
    label: str
    confidence: float
    bbox: Tuple[int, int, int, int]


@dataclass
class Frame:
    frame_id: int
    timestamp: float
    image: np.ndarray

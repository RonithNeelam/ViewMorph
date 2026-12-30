
from dataclasses import dataclass


@dataclass(frozen=True)
class FrameConfig:
    width: int = 200
    height: int = 120

    display_width: int = 400
    display_height: int = 240


@dataclass(frozen=True)
class DetectionConfig:
    model_path: str = "yolo11n.pt"
    image_size: int = 320
    confidence: float = 0.35
    verbose: bool = False


@dataclass(frozen=True)
class PipelineConfig:
    inference_queue_size: int = 1
    fps_report_interval: float = 2.0


FRAME_CONFIG = FrameConfig()
DETECTION_CONFIG = DetectionConfig()
PIPELINE_CONFIG = PipelineConfig()


from ultralytics import YOLO

from vision.models import Detection
from vision.config import DETECTION_CONFIG


class ObjectDetector:
    def __init__(self, config=DETECTION_CONFIG):
        print("Loading YOLO model...")

        self.config = config
        self.model = YOLO(config.model_path)

        print("YOLO model loaded!")

    def detect(self, frame):
        results = self.model.predict(
            source=frame,
            imgsz=self.config.image_size,
            conf=self.config.confidence,
            verbose=self.config.verbose
        )

        detections = []

        for result in results:
            for box in result.boxes:
                x1, y1, x2, y2 = box.xyxy[0].tolist()
                confidence = float(box.conf[0])
                class_id = int(box.cls[0])
                label = self.model.names[class_id]

                detection = Detection(
                    label=label,
                    confidence=confidence,
                    bbox=(
                        int(x1),
                        int(y1),
                        int(x2),
                        int(y2)
                    )
                )

                detections.append(detection)

        return detections

from ultralytics import YOLO


class ObjectDetector:
    def __init__(self, model_path="yolo11n.pt"):
        print("Loading YOLO model...")

        self.model = YOLO(model_path)

        print("YOLO model loaded!")

    def detect(self, frame):
        results = self.model.predict(
            source=frame,
            imgsz=320,
            conf=0.35,
            verbose=False
        )

        detections = []

        for result in results:
            for box in result.boxes:
                x1, y1, x2, y2 = box.xyxy[0].tolist()

                confidence = float(box.conf[0])
                class_id = int(box.cls[0])

                label = self.model.names[class_id]

                detections.append({
                    "label": label,
                    "confidence": confidence,
                    "bbox": (
                        int(x1),
                        int(y1),
                        int(x2),
                        int(y2)
                    )
                })

        return detections

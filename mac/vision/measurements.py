import threading


class PipelineMeasurements:
    def __init__(self):
        self.lock = threading.Lock()

        self.measurements = {
            "Frame Decoding": [],
            "YOLO Inference": [],
            "Display Preparation": []
        }

    def record(self, stage, duration):
        with self.lock:
            self.measurements[stage].append(duration)

    def report(self):
        with self.lock:
            results = {}

            for stage, durations in self.measurements.items():
                if durations:
                    results[stage] = {
                        "count": len(durations),
                        "average": sum(durations) / len(durations),
                        "minimum": min(durations),
                        "maximum": max(durations)
                    }

                else:
                    results[stage] = None

            for stage in self.measurements:
                self.measurements[stage] = []

        return results

    def format_report(self):
        results = self.report()

        lines = ["\nPipeline Processing Times:"]

        for stage, values in results.items():
            if values is None:
                lines.append(f"{stage}: No measurements")

            else:
                lines.append(
                    f"{stage}: "
                    f"Avg {values['average'] * 1000:.2f} ms | "
                    f"Min {values['minimum'] * 1000:.2f} ms | "
                    f"Max {values['maximum'] * 1000:.2f} ms | "
                    f"Samples {values['count']}"
                )

        return "\n".join(lines)
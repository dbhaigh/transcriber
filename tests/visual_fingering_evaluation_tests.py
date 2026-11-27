from __future__ import annotations

import copy
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
from visual_fingering_evaluation import evaluate_dataset, markdown_report


FIXTURE = ROOT / "tests" / "fixtures" / "visual-fingering" / "tiny.json"


class VisualFingeringEvaluationTests(unittest.TestCase):
    def setUp(self):
        self.dataset = json.loads(FIXTURE.read_text(encoding="utf-8"))

    def test_metrics_cover_splits_visibility_open_strings_barres_and_baseline(self):
        report = evaluate_dataset(self.dataset)
        self.assertEqual(report["sample_count"], 4)
        self.assertEqual(set(report["by_split"]), {"train", "validation", "test"})
        self.assertEqual(report["by_split"]["test"]["visual_model"]["notes"], 2)
        self.assertEqual(
            report["by_split"]["test"]["visual_model"]["exact_position_accuracy"],
            0.5)
        self.assertEqual(
            report["by_split"]["test"]["audio_only_ergonomic_baseline"]
            ["exact_position_accuracy"],
            0.5)
        self.assertEqual(
            report["by_visibility"]["visible"]["visual_model"]
            ["exact_position_accuracy"],
            1.0)
        self.assertEqual(
            report["by_visibility"]["occluded"]["visual_model"]
            ["exact_position_accuracy"],
            0.0)
        self.assertEqual(
            report["open_strings"]["audio_only_ergonomic_baseline"]
            ["exact_position_accuracy"],
            1.0)
        self.assertEqual(report["barre_chords"]["visual_model"]["notes"], 1)
        markdown = markdown_report(report)
        self.assertIn("Audio-only ergonomic baseline", markdown)
        self.assertIn("do not establish generalization", markdown)

    def test_missing_splits_and_cross_split_performers_are_rejected(self):
        missing_split = copy.deepcopy(self.dataset)
        missing_split["samples"] = [
            item for item in missing_split["samples"] if item["split"] != "test"]
        with self.assertRaisesRegex(ValueError, "train, validation and test"):
            evaluate_dataset(missing_split)

        leakage = copy.deepcopy(self.dataset)
        leakage["samples"][2]["performer"] = "performer-train"
        with self.assertRaisesRegex(ValueError, "must not cross"):
            evaluate_dataset(leakage)

    def test_model_and_dataset_provenance_are_required(self):
        invalid = copy.deepcopy(self.dataset)
        invalid["model"]["license"] = ""
        with self.assertRaisesRegex(ValueError, "license"):
            evaluate_dataset(invalid)

        invalid = copy.deepcopy(self.dataset)
        invalid["samples"][0]["visual_candidates"][0]["raw_score"] = float("nan")
        with self.assertRaisesRegex(ValueError, "raw_score"):
            evaluate_dataset(invalid)


if __name__ == "__main__":
    unittest.main()

"""Evaluate model-derived guitar positions against explicitly labeled takes."""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import re
import sys
from typing import Any


SPLITS = {"train", "validation", "test"}
VISIBILITY = {"visible", "occluded"}
HASH_PATTERN = re.compile(r"^[0-9a-fA-F]{64}$")


def _position(value: Any, label: str, *, optional: bool = False) -> dict | None:
    if value is None and optional:
        return None
    if not isinstance(value, dict):
        raise ValueError(f"{label} must be a string/fret position or null")
    string_number, fret = value.get("string"), value.get("fret")
    if (isinstance(string_number, bool) or not isinstance(string_number, int) or
            not 1 <= string_number <= 12):
        raise ValueError(f"{label}.string must be an integer from 1 to 12")
    if isinstance(fret, bool) or not isinstance(fret, int) or not 0 <= fret <= 36:
        raise ValueError(f"{label}.fret must be an integer from 0 to 36")
    return {"string": string_number, "fret": fret}


def validate_dataset(dataset: dict) -> None:
    if dataset.get("schema_version") != 1:
        raise ValueError("Visual evaluation dataset schema_version must be 1")
    provenance = dataset.get("dataset")
    model = dataset.get("model")
    samples = dataset.get("samples")
    if not isinstance(provenance, dict) or any(
            not isinstance(provenance.get(key), str) or not provenance[key].strip()
            for key in ("name", "version", "provenance", "license")):
        raise ValueError("Dataset name, version, provenance and license are required")
    if not isinstance(model, dict) or any(
            not isinstance(model.get(key), str) or not model[key].strip()
            for key in ("id", "sha256", "provenance", "license")):
        raise ValueError("Model ID, SHA-256, provenance and license are required")
    if not HASH_PATTERN.fullmatch(model["sha256"]):
        raise ValueError("Model SHA-256 must contain exactly 64 hexadecimal characters")
    if not isinstance(samples, list) or not samples:
        raise ValueError("At least one manually annotated sample is required")
    seen_ids: set[str] = set()
    seen_splits: set[str] = set()
    performers_by_split: dict[str, set[str]] = {split: set() for split in SPLITS}
    for sample in samples:
        if not isinstance(sample, dict):
            raise ValueError("Each visual evaluation sample must be an object")
        sample_id = sample.get("note_id")
        if not isinstance(sample_id, str) or not sample_id or sample_id in seen_ids:
            raise ValueError("Every sample needs a unique non-empty note_id")
        seen_ids.add(sample_id)
        split = sample.get("split")
        if split not in SPLITS:
            raise ValueError(f"Sample {sample_id} needs an explicit train/validation/test split")
        seen_splits.add(split)
        performer = sample.get("performer")
        if not isinstance(performer, str) or not performer.strip():
            raise ValueError(f"Sample {sample_id} needs a performer identifier")
        performers_by_split[split].add(performer)
        visibility = sample.get("visibility")
        if visibility not in VISIBILITY:
            raise ValueError(f"Sample {sample_id} visibility must be visible or occluded")
        truth = _position(sample.get("truth"), f"Sample {sample_id} truth")
        _position(sample.get("audio_only"), f"Sample {sample_id} audio_only",
                  optional=True)
        candidates = sample.get("visual_candidates")
        if not isinstance(candidates, list) or len(candidates) > 128:
            raise ValueError(f"Sample {sample_id} visual_candidates must be a list of at most 128")
        for index, candidate in enumerate(candidates):
            _position(candidate, f"Sample {sample_id} candidate {index}")
            score = candidate.get("raw_score")
            if (isinstance(score, bool) or not isinstance(score, (int, float)) or
                    not math.isfinite(score) or abs(score) > 1e9):
                raise ValueError(f"Sample {sample_id} candidate {index} raw_score is invalid")
        if "barre_chord" in sample and not isinstance(sample["barre_chord"], bool):
            raise ValueError(f"Sample {sample_id} barre_chord must be a boolean")
        if truth["fret"] == 0 and sample.get("open_string", True) is not True:
            raise ValueError(f"Sample {sample_id} open_string conflicts with the zero-fret label")
    if seen_splits != SPLITS:
        raise ValueError("The dataset must explicitly contain train, validation and test samples")
    overlaps = {
        performer: sorted(split for split in SPLITS
                          if performer in performers_by_split[split])
        for performer in set.union(*performers_by_split.values())
    }
    crossing = [performer for performer, splits in overlaps.items() if len(splits) > 1]
    if crossing:
        raise ValueError(
            "Performers must not cross train/validation/test splits: " +
            ", ".join(sorted(crossing)))


def _predict(candidates: list[dict]) -> dict | None:
    if not candidates:
        return None
    # Scores are model outputs, not calibrated probabilities.
    best = max(candidates, key=lambda item: (float(item["raw_score"]), -item["string"],
                                             -item["fret"]))
    return {"string": best["string"], "fret": best["fret"]}


def _accuracy(samples: list[dict], prediction_key: str) -> dict:
    count = len(samples)
    if count == 0:
        return {"notes": 0, "string_accuracy": None, "fret_accuracy": None,
                "exact_position_accuracy": None}
    strings = frets = exact = 0
    for sample in samples:
        truth = sample["truth"]
        prediction = sample[prediction_key]
        if prediction is None:
            continue
        string_ok = prediction["string"] == truth["string"]
        fret_ok = prediction["fret"] == truth["fret"]
        strings += int(string_ok)
        frets += int(fret_ok)
        exact += int(string_ok and fret_ok)
    return {
        "notes": count,
        "string_accuracy": strings / count,
        "fret_accuracy": frets / count,
        "exact_position_accuracy": exact / count,
    }


def _comparison(samples: list[dict]) -> dict:
    visual = _accuracy(samples, "visual_prediction")
    baseline = _accuracy(samples, "audio_only")
    visual_exact = visual["exact_position_accuracy"]
    baseline_exact = baseline["exact_position_accuracy"]
    return {
        "visual_model": visual,
        "audio_only_ergonomic_baseline": baseline,
        "exact_accuracy_difference": (
            visual_exact - baseline_exact
            if visual_exact is not None and baseline_exact is not None else None
        ),
    }


def evaluate_dataset(dataset: dict) -> dict:
    validate_dataset(dataset)
    samples = []
    for raw in dataset["samples"]:
        item = dict(raw)
        item["truth"] = _position(raw["truth"], "truth")
        item["audio_only"] = _position(raw.get("audio_only"), "audio_only",
                                        optional=True)
        item["visual_prediction"] = _predict(raw["visual_candidates"])
        samples.append(item)

    def grouped(key: str, values: set[str]) -> dict:
        return {
            value: _comparison(
                [item for item in samples if str(item.get(key)) == value])
            for value in sorted(values)
        }

    visible = grouped("visibility", VISIBILITY)
    by_split = grouped("split", SPLITS)
    by_performer = grouped(
        "performer", {item["performer"] for item in samples})
    open_samples = [item for item in samples if item["truth"]["fret"] == 0]
    barre_samples = [item for item in samples if item.get("barre_chord") is True]
    return {
        "schema_version": 1,
        "dataset": dataset["dataset"],
        "model": dataset["model"],
        "sample_count": len(samples),
        "overall": _comparison(samples),
        "by_split": by_split,
        "by_visibility": visible,
        "open_strings": _comparison(open_samples),
        "barre_chords": _comparison(barre_samples),
        "by_performer": by_performer,
        "limitations": [
            "Raw model scores are ranking values, not correctness probabilities.",
            "Results describe only the supplied annotated takes and splits.",
            "Synthetic or self-recorded results do not establish generalization.",
            "No visual_disagreement_cost change is justified by this report alone.",
        ],
    }


def markdown_report(report: dict) -> str:
    rows = ["# Visual fingering evaluation", "",
            f"- Dataset: {report['dataset']['name']} {report['dataset']['version']}",
            f"- Dataset provenance/license: {report['dataset']['provenance']} / "
            f"{report['dataset']['license']}",
            f"- Model: {report['model']['id']} (SHA-256 `{report['model']['sha256']}`)",
            f"- Model provenance/license: {report['model']['provenance']} / "
            f"{report['model']['license']}",
            f"- Annotated notes: {report['sample_count']}", "",
            "| Group | Model string | Model fret | Model exact | Audio-only ergonomic baseline exact | Difference |",
            "|---|---:|---:|---:|---:|---:|"]

    def row(label: str, comparison: dict) -> None:
        visual = comparison["visual_model"]
        baseline = comparison["audio_only_ergonomic_baseline"]
        values = (visual["string_accuracy"], visual["fret_accuracy"],
                  visual["exact_position_accuracy"],
                  baseline["exact_position_accuracy"],
                  comparison["exact_accuracy_difference"])
        formatted = ["n/a" if value is None else f"{value:.3f}" for value in values]
        rows.append(f"| {label} ({visual['notes']}) | " +
                    " | ".join(formatted) + " |")

    row("overall", report["overall"])
    for section in ("by_split", "by_visibility", "by_performer"):
        for name, comparison in report[section].items():
            row(f"{section}: {name}", comparison)
    row("open strings", report["open_strings"])
    row("barre chords", report["barre_chords"])
    rows.extend(["", "## Limits", ""])
    rows.extend(f"- {item}" for item in report["limitations"])
    rows.append("")
    return "\n".join(rows)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path,
                        help="JSON with take labels, split, provenance and model metadata")
    parser.add_argument("--output-json", type=Path)
    parser.add_argument("--output-markdown", type=Path)
    args = parser.parse_args(argv)
    try:
        dataset = json.loads(args.dataset.read_text(encoding="utf-8"))
        report = evaluate_dataset(dataset)
        output = json.dumps(report, indent=2, sort_keys=True) + "\n"
        if args.output_json:
            args.output_json.parent.mkdir(parents=True, exist_ok=True)
            args.output_json.write_text(output, encoding="utf-8")
        else:
            sys.stdout.write(output)
        if args.output_markdown:
            args.output_markdown.parent.mkdir(parents=True, exist_ok=True)
            args.output_markdown.write_text(markdown_report(report), encoding="utf-8")
        return 0
    except (OSError, json.JSONDecodeError, ValueError, KeyError) as exception:
        print(f"visual-fingering-evaluation: {exception}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())

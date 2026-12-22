"""Tests for check_models.py. Run: python3 -m pytest scripts/test_check_models.py"""
from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

SPEC = importlib.util.spec_from_file_location("check_models", Path(__file__).with_name("check_models.py"))
check_models = importlib.util.module_from_spec(SPEC)
sys.modules["check_models"] = check_models  # dataclasses look their module up
SPEC.loader.exec_module(check_models)


def test_parse_google_strips_prefix_and_skips_non_chat() -> None:
    body = {"models": [
        {"name": "models/gemini-4-argon", "inputTokenLimit": 1048576, "outputTokenLimit": 32768,
         "supportedGenerationMethods": ["generateContent"]},
        {"name": "models/gemini-embedding-2", "supportedGenerationMethods": ["embedContent"]},
    ]}
    live = check_models.parse_list("google", body)
    assert [(m.id, m.context, m.max_output) for m in live] == [("gemini-4-argon", 1048576, 32768)]


def test_parse_anthropic_reads_limits_and_retirement() -> None:
    body = {"data": [{"id": "claude-x", "max_input_tokens": 200000, "max_tokens": 64000,
                      "retires_at": "2027-01-22T20:00:00Z"}]}
    [model] = check_models.parse_list("anthropic", body)
    assert (model.context, model.max_output) == (200000, 64000)
    assert model.retiring.startswith("retires_at=")


def test_compare_reports_missing_output_retired_and_new() -> None:
    entries = [
        {"id": "fam-2-pro", "picker": True, "max_output_tokens": 65536, "context_window": 1000},
        {"id": "fam-2-gone", "picker": True},
        {"id": "fam-1-old", "retired": "2026-12-13"},
        {"id": "fam-1-back", "retired": "2026-12-13"},
        {"id": "fam-1", "ids": ["fam-1-latest"], "aliases": ["fam-1-former"]},
    ]
    live = [
        check_models.LiveModel("fam-2-pro", 1000, 32768),
        check_models.LiveModel("fam-1-back"),
        check_models.LiveModel("fam-1-latest"),
        check_models.LiveModel("fam-1-former"),
        check_models.LiveModel("fam-2-ultra"),
    ]
    report = check_models.ProviderReport("vendor")
    check_models.compare(report, entries, live)
    assert any("output: fam-2-pro" in line for line in report.errors)
    assert any("missing: fam-2-gone (picker)" in line for line in report.errors)
    assert any("retired: fam-1-back" in line for line in report.warnings)
    assert not any("fam-1-old" in line for line in report.errors + report.warnings)
    assert not any("missing: fam-1 " in line for line in report.errors + report.warnings)
    assert any("fam-2-ultra" in line for line in report.info)
    assert not any("fam-1-former" in line for line in report.info)


def test_headers_follow_profile_auth() -> None:
    google = check_models.models_headers({"auth": "bearer", "models_auth": "x-goog-api-key"}, "k1")
    assert google["x-goog-api-key"] == "k1" and "Authorization" not in google
    both = check_models.models_headers({"auth": "x-api-key+bearer"}, "k2")
    assert both["x-api-key"] == "k2" and both["Authorization"] == "Bearer k2"


def test_redact_hides_the_key() -> None:
    assert "secret-key" not in check_models.redact("bad key secret-key here", ["secret-key"])


def test_expand_url_origin_and_base() -> None:
    assert check_models.expand_url("{origin}/models", "https://api.deepseek.com/anthropic") == "https://api.deepseek.com/models"
    assert check_models.expand_url("{base}/v1/models", "https://api.openai.com/") == "https://api.openai.com/v1/models"

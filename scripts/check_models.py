#!/usr/bin/env python3
"""Check every model in KismetAI/Config/models.json against the providers' live model lists.

Run it before each release. A model ID the provider does not list is a run that fails
on arrival (HTTP 404/400), so the catalog must name only models the provider serves.

For each fixed-catalog profile in Config/providers.json (the ones without
"custom_models"), the script reads the provider's list-models endpoint and reports:

  missing    a catalog ID (or every one of its "ids") that the list does not name.
             Picker rows are errors; non-picker rows (capability lookups for older
             IDs) are warnings.
  retiring   the provider marks the model deprecated or gives it a retirement date.
  output     the catalog's max_output_tokens is above the provider's own limit, so
             a request the plugin builds can be rejected.
  context    the catalog's context window differs from the provider's (info).
  retired    an entry marked "retired" that the provider lists again (warning);
             a retired entry that stays unlisted is expected and not reported.
  new        listed IDs that share a catalog family but are not in the catalog (info).

It also checks each "openrouter_id" against OpenRouter's public list, and the
catalog rows that belong to the openrouter profile.

Only list endpoints are called (GET, read-only). A list shows what one key can see:
a model missing from one account's list can still exist for another key tier or
region, and a listed model can still be refused for another account. Read the
report with that in mind.

Keys come from the environment variables named by each profile's "key_env"
(ANTHROPIC_API_KEY, OPENAI_API_KEY, GEMINI_API_KEY, ...). They are sent only to that
provider's own list URL, never printed, logged or written to disk. A provider
without a key is reported as not checked.

  --plugin-cache DIR  reads the lists the plugin itself fetched instead
                      (~/.kismet/models_cache by default; no keys needed). The
                      report gives each list's age.

Usage:
    python3 scripts/check_models.py                    # keys from the environment
    python3 scripts/check_models.py --plugin-cache     # lists the plugin cached
    python3 scripts/check_models.py --provider google  # one provider
    python3 scripts/check_models.py --json             # machine-readable report

Exit status: 0 when no errors, 1 when there are errors, 2 when a requested provider
could not be checked and --strict is given.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parent.parent
CONFIG = REPO / "KismetAI" / "Config"
OPENROUTER_LIST = "https://openrouter.ai/api/v1/models"
TIMEOUT_SECONDS = 30

# Profiles whose providers.json entry has no models_url, with the list endpoint
# their vendor documents. Checked the same way, with the profile's key.
EXTRA_LIST_URLS: dict[str, tuple[str, str]] = {
    # id: (url, format)
    "zai": ("https://api.z.ai/api/paas/v4/models", "openai"),
    "minimax": ("https://api.minimax.io/v1/models", "openai"),
}


@dataclass
class LiveModel:
    id: str
    context: int = 0
    max_output: int = 0
    retiring: str = ""


@dataclass
class ProviderReport:
    provider: str
    checked: bool = False
    source: str = ""
    note: str = ""
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    info: list[str] = field(default_factory=list)


def expand_url(template: str, base: str) -> str:
    base = base.rstrip("/")
    origin = base
    scheme = base.find("://")
    if scheme >= 0:
        slash = base.find("/", scheme + 3)
        if slash >= 0:
            origin = base[:slash]
    return template.replace("{base}", base).replace("{origin}", origin)


def as_int(value: Any) -> int:
    return int(value) if isinstance(value, (int, float)) and value > 0 else 0


def parse_list(fmt: str, body: Any) -> list[LiveModel]:
    models: list[LiveModel] = []
    if fmt == "google":
        for item in body.get("models", []):
            methods = item.get("supportedGenerationMethods")
            if isinstance(methods, list) and "generateContent" not in methods:
                continue
            name = str(item.get("name", "")).removeprefix("models/")
            if name:
                models.append(LiveModel(name, as_int(item.get("inputTokenLimit")), as_int(item.get("outputTokenLimit"))))
        return models
    for item in body.get("data", []):
        model_id = str(item.get("id", ""))
        if not model_id:
            continue
        top = item.get("top_provider") if isinstance(item.get("top_provider"), dict) else {}
        context = as_int(item.get("max_input_tokens")) or as_int(item.get("context_window")) \
            or as_int(item.get("context_length"))
        output = as_int(item.get("max_output_tokens")) or as_int(top.get("max_completion_tokens"))
        if fmt == "anthropic":
            output = as_int(item.get("max_tokens"))
        retiring = ""
        for key in ("retires_at", "deprecated_at", "shutdown_date", "expiration_date"):
            if item.get(key):
                retiring = f"{key}={item[key]}"
                break
        models.append(LiveModel(model_id, context, output, retiring))
    return models


def models_headers(profile: dict[str, Any], key: str) -> dict[str, str]:
    headers = {"Accept": "application/json", "User-Agent": "kismet-model-check"}
    auth = profile.get("models_auth") or profile.get("auth") or "bearer"
    if auth == "x-goog-api-key":
        headers["x-goog-api-key"] = key
    else:
        if "x-api-key" in auth:
            headers["x-api-key"] = key
        if "bearer" in auth:
            headers["Authorization"] = f"Bearer {key}"
    headers.update(profile.get("models_headers") or {})
    return headers


def redact(text: str, secrets: list[str]) -> str:
    for secret in secrets:
        if secret:
            text = text.replace(secret, "<key>")
    return re.sub(r"\s+", " ", text)[:200]


def fetch_json(url: str, headers: dict[str, str], secrets: list[str]) -> tuple[Any, str]:
    request = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with urllib.request.urlopen(request, timeout=TIMEOUT_SECONDS) as response:
            return json.loads(response.read().decode("utf-8")), ""
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", "replace") if error.fp else ""
        return None, f"HTTP {error.code}: {redact(detail, secrets)}"
    except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as error:
        return None, redact(f"{type(error).__name__}: {error}", secrets)


def read_cache(cache_dir: Path, provider: str) -> tuple[Any, str, str]:
    path = cache_dir / f"{provider}.json"
    if not path.is_file():
        return None, "", f"no cached list at {path}"
    try:
        cached = json.loads(path.read_text(encoding="utf-8"))
        body = json.loads(cached.get("body", ""))
    except (OSError, json.JSONDecodeError) as error:
        return None, "", f"unreadable cache: {error}"
    age_hours = (time.time() - float(cached.get("fetched_at", 0))) / 3600.0
    return body, f"plugin cache, {age_hours:.1f} h old", ""


def family(model_id: str) -> str:
    # gemini-4-argon -> gemini-4, gpt-6.1-sol -> gpt-6, claude-opus-5-5 -> claude-opus
    match = re.match(r"([a-z]+(?:-[a-z]+)*-?\d+)", model_id.lower())
    return match.group(1).split(".")[0] if match else model_id.lower()


def compare(report: ProviderReport, entries: list[dict[str, Any]], live: list[LiveModel]) -> None:
    by_id = {model.id.lower(): model for model in live}
    families = set()
    known = set()
    for entry in entries:
        names = [entry["id"], *entry.get("ids", [])]
        known.update(name.lower() for name in names)
        families.add(family(entry["id"]))
        match = next((by_id[name.lower()] for name in names if name.lower() in by_id), None)
        label = f"{entry['id']}{' (picker)' if entry.get('picker') else ''}"
        if entry.get("retired"):
            if match:
                report.warnings.append(f"retired: {label} is marked retired ({entry['retired']}) but is listed again")
            continue
        if not match:
            (report.errors if entry.get("picker") else report.warnings).append(f"missing: {label} is not listed")
            continue
        if match.retiring:
            (report.errors if entry.get("picker") else report.warnings).append(f"retiring: {label} {match.retiring}")
        catalog_output = as_int(entry.get("max_output_tokens"))
        if match.max_output and catalog_output > match.max_output:
            report.errors.append(f"output: {label} max_output_tokens {catalog_output} > provider limit {match.max_output}")
        catalog_context = as_int(entry.get("context_window"))
        if match.context and catalog_context and catalog_context != match.context:
            report.info.append(f"context: {label} catalog {catalog_context}, provider {match.context}")
    newer = sorted(model.id for model in live
                   if model.id.lower() not in known and family(model.id) in families)
    if newer:
        report.info.append("new: listed in a catalog family but not in models.json: " + ", ".join(newer))


def check_openrouter_ids(report: ProviderReport, models: list[dict[str, Any]], live: list[LiveModel]) -> None:
    by_id = {model.id.lower(): model for model in live}
    for entry in models:
        alt = entry.get("openrouter_id")
        if not alt:
            continue
        found = by_id.get(alt.lower())
        if not found:
            report.warnings.append(f"missing: openrouter_id {alt} (for {entry['id']}) is not listed")
        elif found.retiring:
            report.warnings.append(f"retiring: openrouter_id {alt} {found.retiring}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--provider", action="append", help="check only this profile id (repeatable)")
    parser.add_argument("--plugin-cache", nargs="?", const=str(Path.home() / ".kismet" / "models_cache"),
                        help="read the lists the plugin cached instead of calling the providers")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    parser.add_argument("--strict", action="store_true", help="exit 2 when a provider could not be checked")
    args = parser.parse_args()

    providers = json.loads((CONFIG / "providers.json").read_text(encoding="utf-8"))["providers"]
    models = [m for m in json.loads((CONFIG / "models.json").read_text(encoding="utf-8"))["models"]
              if m.get("id") and not m.get("pattern_only")]
    wanted = set(args.provider or [])
    reports: list[ProviderReport] = []
    openrouter_live: list[LiveModel] | None = None

    for profile in providers:
        pid = profile["id"]
        entries = [m for m in models if m.get("provider") == pid]
        if wanted and pid not in wanted:
            continue
        if profile.get("custom_models") and pid != "openrouter":
            continue  # takes any id; nothing in the catalog to check
        if not entries and pid != "openrouter":
            continue
        report = ProviderReport(pid)
        reports.append(report)
        url_template, fmt = profile.get("models_url"), profile.get("models_format")
        if not url_template and pid in EXTRA_LIST_URLS:
            url_template, fmt = EXTRA_LIST_URLS[pid]
            report.note = "list URL from check_models.py, not providers.json"
        if not url_template or not fmt:
            report.note = "no list endpoint known"
            continue

        if args.plugin_cache:
            body, report.source, problem = read_cache(Path(args.plugin_cache).expanduser(), pid)
        else:
            key = os.environ.get(profile.get("key_env") or "", "").strip()
            if not key and pid != "openrouter":
                report.note = f"no key in {profile.get('key_env')}"
                continue
            url = expand_url(url_template, profile.get("base_url", ""))
            headers = models_headers(profile, key) if key else {"Accept": "application/json"}
            body, problem = fetch_json(url, headers, [key])
            report.source = "live list"
        if body is None:
            report.note = problem
            continue
        live = parse_list(fmt, body)
        report.checked = True
        report.source += f", {len(live)} models"
        compare(report, entries, live)
        if pid == "openrouter":
            openrouter_live = live

    if not wanted or "openrouter" in wanted:
        report = next((r for r in reports if r.provider == "openrouter"), None)
        if openrouter_live is None and not args.plugin_cache:
            body, problem = fetch_json(OPENROUTER_LIST, {"Accept": "application/json"}, [])
            openrouter_live = parse_list("openrouter", body) if body is not None else None
        if report and openrouter_live is not None:
            check_openrouter_ids(report, models, openrouter_live)

    errors = sum(len(r.errors) for r in reports)
    unchecked = [r.provider for r in reports if not r.checked]
    if args.json:
        print(json.dumps({"checked_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
                          "reports": [r.__dict__ for r in reports]}, indent=2))
    else:
        for r in reports:
            state = f"checked ({r.source})" if r.checked else f"NOT CHECKED: {r.note}"
            print(f"\n== {r.provider}: {state}")
            if r.checked and r.note:
                print(f"   note: {r.note}")
            for line in r.errors:
                print(f"   ERROR   {line}")
            for line in r.warnings:
                print(f"   warning {line}")
            for line in r.info:
                print(f"   info    {line}")
            if r.checked and not (r.errors or r.warnings):
                print("   every catalog model is listed")
        print(f"\n{errors} error(s); not checked: {', '.join(unchecked) or 'none'}")
    if errors:
        return 1
    return 2 if args.strict and unchecked else 0


if __name__ == "__main__":
    sys.exit(main())

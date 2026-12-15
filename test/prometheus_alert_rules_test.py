#!/usr/bin/env python3
"""Validate deploy/prometheus/alert_rules.yml structure, metric existence, and (if reachable) PromQL."""
import json
import re
import sys
import urllib.parse
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RULES_PATH = ROOT / "deploy" / "prometheus" / "alert_rules.yml"
PROM = "http://127.0.0.1:9090"

METRIC_SOURCES = [
    ROOT / "runtime" / "metrics" / "PrometheusMetrics.cpp",
    ROOT / "runtime" / "metrics" / "OpsMetrics.cpp",
    ROOT / "runtime" / "metrics" / "OpsMetricsAoi.cpp",
    ROOT / "runtime" / "metrics" / "OpsMetricsRuntime.cpp",
    ROOT / "runtime" / "outbox" / "ControlResponseOutbox.cpp",
    ROOT / "runtime" / "transport" / "ReplyStage.cpp",
    ROOT / "runtime" / "aoi" / "AoiEvidencePrometheus.cpp",
    ROOT / "base" / "PacketTiming.cpp",
]

METRIC_RE = re.compile(r"\b((?:lunaserver|process)_[a-zA-Z0-9_]+)\b")


def fail(msg):
    print("FAIL:", msg, file=sys.stderr)
    sys.exit(1)


def parse_rules(text):
    rules = []
    cur = None
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("- alert:"):
            if cur:
                rules.append(cur)
            cur = {"alert": line.split(":", 1)[1].strip()}
        elif cur is not None:
            for key in ("expr", "for", "severity", "summary", "description"):
                prefix = key + ":"
                if line.startswith(prefix):
                    cur[key] = line.split(":", 1)[1].strip()
    if cur:
        rules.append(cur)
    return rules


def collect_exported_metrics():
    corpus = []
    for p in METRIC_SOURCES:
        if p.exists():
            corpus.append(p.read_text(encoding="utf-8", errors="ignore"))
    joined = "\n".join(corpus)
    return set(METRIC_RE.findall(joined))


def prometheus_reachable():
    try:
        with urllib.request.urlopen(PROM + "/-/ready", timeout=2) as resp:
            return resp.status == 200
    except Exception:
        return False


def check_promql(expr):
    url = PROM + "/api/v1/query?" + urllib.parse.urlencode({"query": expr})
    try:
        with urllib.request.urlopen(url, timeout=10) as resp:
            body = json.loads(resp.read().decode("utf-8"))
    except Exception as exc:
        fail("prometheus query failed for %s: %s" % (expr, exc))
    if body.get("status") != "success":
        fail("invalid PromQL in alert rule: %s error=%s" % (expr, body.get("error")))


def main():
    if not RULES_PATH.exists():
        fail("missing %s" % RULES_PATH)
    text = RULES_PATH.read_text(encoding="utf-8")
    rules = parse_rules(text)
    if len(rules) < 15:
        fail("expected >= 15 alert rules, found %d" % len(rules))

    exported = collect_exported_metrics()
    seen_names = set()
    referenced_metrics = set()
    for r in rules:
        name = r.get("alert", "")
        if not name or name in seen_names:
            fail("empty or duplicate alert name: %r" % (name,))
        seen_names.add(name)
        for req in ("expr", "for", "severity", "summary", "description"):
            if not r.get(req):
                fail("alert %s missing required field %s" % (name, req))
        if r["severity"] not in ("critical", "warning", "info"):
            fail("alert %s has unexpected severity %s" % (name, r["severity"]))
        for m in METRIC_RE.findall(r["expr"]):
            referenced_metrics.add(m)
            if m not in exported:
                fail("alert %s references unknown metric %s" % (name, m))

    prom_checked = 0
    if prometheus_reachable():
        for r in rules:
            check_promql(r["expr"])
            prom_checked += 1

    print(
        "prometheus_alert_rules_test OK rules=%d metrics=%d prom_checked=%d"
        % (len(rules), len(referenced_metrics), prom_checked)
    )


if __name__ == "__main__":
    main()

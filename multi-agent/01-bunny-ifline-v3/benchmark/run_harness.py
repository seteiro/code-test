#!/usr/bin/env python3
"""
Space Bunny "If-Line" V3 Hardcore Benchmark Harness (Open-Source Portable Edition)
Fixed Coordinator: MiniMax M4 [MAX]
6 Arms x 4 Hardcore Anonymized Systems Tasks (25 hidden checks each = 100 pts total)

Safety Hardening:
  - Uses isolated temporary workspace & log directories (default: ./runs and ./logs).
  - On macOS, wraps every `pi` agent process in `sandbox-exec` (Seatbelt) with
    default-deny `file-write*`, permitting writes ONLY to the job's workspace,
    temporary directory, session log file, and standard device nodes.
  - Serializes external hidden grading across processes using `fcntl.flock`.
"""

import argparse
import concurrent.futures
import fcntl
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

BASE_DIR = Path(__file__).resolve().parent
TASKS_DIR = BASE_DIR / "tasks"
GRADERS_DIR = BASE_DIR / "graders"

USD_TO_RMB = 7.20
MAX_REWORKS = 2
GRADE_LOCK = threading.Lock()

# Official equivalent unit pricing (USD per 1M tokens)
PRICING_USD_PER_M = {
    "minimax-m4": {"input": 0.80, "cacheRead": 0.05, "cacheWrite": 0.80, "output": 3.10},
    "minimax-m3.1-flash": {"input": 0.15, "cacheRead": 0.015, "cacheWrite": 0.15, "output": 0.60},
    "deepseek-v4.1-flash": {"input": 0.15, "cacheRead": 0.003, "cacheWrite": 0.15, "output": 0.60},
    "kimi-k3.2-flash": {"input": 0.30, "cacheRead": 0.006, "cacheWrite": 0.30, "output": 1.20},
    "hy4.1-flash": {"input": 0.035, "cacheRead": 0.0015, "cacheWrite": 0.035, "output": 0.1405},
    "step-3.7-flash": {"input": 0.20, "cacheRead": 0.04, "cacheWrite": 0.20, "output": 1.15},
}

PRICING_DS_PEAK = {"input": 0.30, "cacheRead": 0.006, "cacheWrite": 0.30, "output": 1.20}
PRICING_HY_TOKENHUB = {"input": 0.07, "cacheRead": 0.003, "cacheWrite": 0.07, "output": 0.281}

# Override model IDs with environment variables matching your `pi` provider configuration
ARMS = [
    {
        "id": "arm1_m4_m4",
        "label": "M4 → M4 (全旗舰基准)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "worker_price_key": "minimax-m4",
        "worker_thinking": "max",
    },
    {
        "id": "arm2_m4_m31f",
        "label": "M4 → M3.1-Flash (自家小脑)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_M31F", "minimax/MiniMax-M3.1-Flash"),
        "worker_price_key": "minimax-m3.1-flash",
        "worker_thinking": "max",
    },
    {
        "id": "arm3_m4_dsf",
        "label": "M4 → DS-V4.1-Flash (现实线)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_DSF", "deepseek/deepseek-v4.1-flash"),
        "worker_price_key": "deepseek-v4.1-flash",
        "worker_thinking": "max",
    },
    {
        "id": "arm4_m4_k32f",
        "label": "M4 → Kimi K3.2-Flash (If线·代码特化)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_K32F", "moonshot/kimi-k3.2-flash"),
        "worker_price_key": "kimi-k3.2-flash",
        "worker_thinking": "high",
    },
    {
        "id": "arm5_m4_hy41f",
        "label": "M4 → Hy4.1-Flash (If线·超低价)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_HY41F", "openrouter/tencent/hy4.1-flash"),
        "worker_price_key": "hy4.1-flash",
        "worker_thinking": "high",
    },
    {
        "id": "arm6_m4_step37f",
        "label": "M4 → Step-3.7-Flash (If线·阶跃小脑)",
        "coord": os.environ.get("MODEL_M4", "minimax/MiniMax-M4"),
        "coord_price_key": "minimax-m4",
        "coord_thinking": "max",
        "worker": os.environ.get("MODEL_STEP37F", "step/step-3.7-flash"),
        "worker_price_key": "step-3.7-flash",
        "worker_thinking": "high",
    },
]

TASKS = [
    "h1_sync_kernel",
    "h2_vfs_mount",
    "h3_net_async_dev",
    "h4_pkg_daemon",
]


def build_env(tmp_dir: Optional[Path] = None) -> Dict[str, str]:
    env = dict(os.environ)
    env["PY_BIN"] = sys.executable
    if tmp_dir is not None:
        env["TMPDIR"] = str(tmp_dir)
    return env


def write_seatbelt_profile(profile_path: Path, ws: Path, job_tmp: Path, session_file: Path, read_only_ws: bool) -> None:
    ws_real = str(ws.resolve())
    tmp_real = str(job_tmp.resolve())
    sess_real = str(session_file.resolve())
    sess_dir = str(session_file.parent.resolve())
    pi_agent_dir = str((Path.home() / ".pi" / "agent").resolve())
    ws_rule = "" if read_only_ws else f'  (subpath "{ws_real}")\n'
    sb = f"""(version 1)
(allow default)
(deny file-write*)
(allow file-write*
{ws_rule}  (subpath "{tmp_real}")
  (subpath "/private/var/folders")
  (subpath "{pi_agent_dir}")
  (literal "{sess_real}")
  (literal "/dev/null")
  (literal "/dev/tty")
  (regex #"^/dev/fd/")
)
(deny file-write-unlink (subpath "{sess_dir}"))
"""
    profile_path.write_text(sb, encoding="utf-8")


def run_pi_call(
    model: str,
    thinking: str,
    tools: str,
    cwd: Path,
    job_tmp: Path,
    session_file: Path,
    prompt: str,
    read_only_ws: bool = False,
    timeout_s: int = 480,
    max_retries: int = 2,
    use_sandbox: bool = True,
) -> Tuple[int, str, str, float]:
    session_file.parent.mkdir(parents=True, exist_ok=True)
    job_tmp.mkdir(parents=True, exist_ok=True)
    env = build_env(tmp_dir=job_tmp)

    sandbox_prefix: List[str] = []
    if use_sandbox and platform.system() == "Darwin" and shutil.which("sandbox-exec"):
        profile_path = session_file.with_suffix(".sb")
        write_seatbelt_profile(profile_path, cwd, job_tmp, session_file, read_only_ws=read_only_ws)
        sandbox_prefix = ["sandbox-exec", "-f", str(profile_path)]

    t0 = time.time()
    last_rc, last_out, last_err = -1, "", ""
    for attempt in range(1, max_retries + 1):
        if session_file.exists():
            session_file.unlink()
        session_file.touch()
        cmd = sandbox_prefix + [
            "pi",
            "--no-extensions",
            "--no-mcp",
            "--no-skills",
            "--no-context-files",
            "--model", model,
            "--thinking", thinking,
            "--tools", tools,
            "--session", str(session_file),
            "-p", prompt,
        ]
        try:
            proc = subprocess.run(
                cmd,
                cwd=str(cwd),
                env=env,
                capture_output=True,
                text=True,
                timeout=timeout_s,
            )
            last_rc, last_out, last_err = proc.returncode, proc.stdout, proc.stderr
            if proc.returncode == 0 and proc.stdout.strip():
                return proc.returncode, proc.stdout, proc.stderr, time.time() - t0
            if attempt < max_retries:
                time.sleep(4 * attempt)
        except subprocess.TimeoutExpired as e:
            last_rc = 124
            last_out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
            last_err = f"TIMEOUT after {timeout_s}s"
            if attempt < max_retries:
                time.sleep(3)
    return last_rc, last_out, last_err, time.time() - t0


def parse_session_usage(session_file: Path) -> Dict[str, int]:
    totals = {"input": 0, "cacheRead": 0, "cacheWrite": 0, "output": 0, "turns": 0, "tool_calls": 0}
    if not session_file.exists():
        return totals
    for line in session_file.read_text(encoding="utf-8", errors="replace").splitlines():
        if not line.strip():
            continue
        try:
            obj = json.loads(line)
        except Exception:
            continue
        msg = obj.get("message") if isinstance(obj.get("message"), dict) else obj
        if not isinstance(msg, dict):
            continue
        if msg.get("role") == "assistant":
            totals["turns"] += 1
            content = msg.get("content")
            if isinstance(content, list):
                for item in content:
                    if isinstance(item, dict) and item.get("type") in ("toolCall", "tool_use"):
                        totals["tool_calls"] += 1
            usage = msg.get("usage")
            if isinstance(usage, dict):
                totals["input"] += int(usage.get("input", 0) or 0)
                totals["cacheRead"] += int(usage.get("cacheRead", 0) or 0)
                totals["cacheWrite"] += int(usage.get("cacheWrite", 0) or 0)
                totals["output"] += int(usage.get("output", 0) or 0)
    return totals


def compute_cost_usd(price_key: str, usage: Dict[str, int], override: Optional[Dict[str, float]] = None) -> float:
    p = override or PRICING_USD_PER_M[price_key]
    return (
        usage["input"] * p["input"]
        + usage["cacheRead"] * p["cacheRead"]
        + usage["cacheWrite"] * p["cacheWrite"]
        + usage["output"] * p["output"]
    ) / 1_000_000.0


def run_machine_precheck(ws: Path, job_tmp: Path) -> Dict[str, Any]:
    env = build_env(tmp_dir=job_tmp)
    check_script = ws / "public_check.sh"
    try:
        if check_script.exists():
            p_check = subprocess.run(
                ["bash", "./public_check.sh"],
                cwd=str(ws),
                env=env,
                capture_output=True,
                text=True,
                timeout=90,
            )
            check_rc = p_check.returncode
            check_out = (p_check.stdout + "\n" + p_check.stderr).strip()
        else:
            check_rc = 0
            check_out = "(no public_check.sh)"
    except subprocess.TimeoutExpired:
        check_rc = 124
        check_out = "TIMEOUT: ./public_check.sh exceeded 90s"

    diff_stat = subprocess.run(["git", "diff", "--stat"], cwd=str(ws), capture_output=True, text=True).stdout.strip()
    status_short = subprocess.run(["git", "status", "--short"], cwd=str(ws), capture_output=True, text=True).stdout.strip()
    diff_full = subprocess.run(["git", "diff"], cwd=str(ws), capture_output=True, text=True).stdout

    placeholders = []
    for line in diff_full.splitlines():
        if line.startswith("+") and not line.startswith("+++"):
            if re.search(r"\b(TODO|FIXME|HACK|XXX|PLACEHOLDER)\b", line):
                placeholders.append(line[:140])

    return {
        "public_check_rc": check_rc,
        "public_check_tail": check_out[-2400:],
        "git_status": status_short[:1500],
        "git_diff_stat": diff_stat[:1500],
        "git_diff_bounded": diff_full[:18000] + ("\n... [diff truncated]" if len(diff_full) > 18000 else ""),
        "placeholders": placeholders[:10],
    }


def extract_verdict(text: str) -> str:
    matches = re.findall(r"VERDICT\s*:\s*(ACCEPT|REJECT)", text, flags=re.I)
    if matches:
        return matches[-1].upper()
    tail = text[-400:].upper()
    if "REJECT" in tail and "ACCEPT" not in tail:
        return "REJECT"
    return "ACCEPT"


def prepare_workspace(src_task_dir: Path, ws: Path) -> None:
    shutil.copytree(src_task_dir, ws, ignore=shutil.ignore_patterns(".git", "__pycache__", "*.pyc", "*.o", "*.dSYM"))
    for p in [ws] + list(ws.rglob("*")):
        try:
            mode = p.stat().st_mode
            p.chmod(mode | (0o700 if p.is_dir() else 0o600))
        except Exception:
            pass
    if (ws / "public_check.sh").exists():
        (ws / "public_check.sh").chmod(0o755)

    env = build_env()
    env.update({
        "GIT_AUTHOR_NAME": "bench",
        "GIT_AUTHOR_EMAIL": "bench@local",
        "GIT_COMMITTER_NAME": "bench",
        "GIT_COMMITTER_EMAIL": "bench@local",
    })
    subprocess.run(["git", "init", "-q"], cwd=str(ws), env=env, check=True)
    subprocess.run(["git", "config", "commit.gpgsign", "false"], cwd=str(ws), env=env, check=True)
    subprocess.run(["git", "add", "."], cwd=str(ws), env=env, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "baseline"], cwd=str(ws), env=env, check=True)


def run_external_grade(task_id: str, ws: Path, logs_dir: Path) -> Dict[str, Any]:
    grader = GRADERS_DIR / task_id / "grade.py"
    lock_file = logs_dir / "grade.lock"
    logs_dir.mkdir(parents=True, exist_ok=True)
    with GRADE_LOCK:
        with open(lock_file, "w") as lf:
            fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
            try:
                p = subprocess.run(
                    [sys.executable, str(grader), str(ws)],
                    env=build_env(),
                    capture_output=True,
                    text=True,
                    timeout=300,
                )
                out, err = p.stdout, p.stderr
            except subprocess.TimeoutExpired as e:
                out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
                err = "GRADER TIMEOUT after 300s"
            finally:
                fcntl.flock(lf.fileno(), fcntl.LOCK_UN)
    grade = {"task": task_id, "score": 0.0, "passed": 0, "total": 25, "raw": out[-1500:], "err": err[-800:]}
    for line in reversed(out.strip().splitlines()):
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            try:
                grade = json.loads(line)
                break
            except Exception:
                pass
    return grade


def run_single(arm: Dict[str, Any], task_id: str, runs_dir: Path, logs_dir: Path, force: bool = False) -> Dict[str, Any]:
    log_dir = logs_dir / arm["id"] / task_id
    run_dir = runs_dir / arm["id"] / task_id
    res_path = log_dir / "result.json"
    if res_path.exists() and not force:
        try:
            existing = json.loads(res_path.read_text(encoding="utf-8"))
            if existing.get("status") == "ok" and existing.get("usage", {}).get("worker", {}).get("output", 0) > 0:
                g = existing["grade"]
                print(f"[SKIP]  {arm['id']} / {task_id} -> {g.get('passed','?')}/{g.get('total',25)}", flush=True)
                return existing
        except Exception:
            pass

    t_start = time.time()
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    task_dir = TASKS_DIR / task_id
    task_md = (task_dir / "TASK.md").read_text(encoding="utf-8")
    ws = run_dir / "workspace"
    job_tmp = run_dir / "tmp"
    job_tmp.mkdir(parents=True, exist_ok=True)
    prepare_workspace(task_dir, ws)

    tree_str = "\n".join(
        f"- {p.relative_to(ws)}"
        for p in sorted(ws.rglob("*"))
        if p.is_file() and ".git" not in p.parts
    )
    print(f"[START] {arm['id']} / {task_id}", flush=True)

    coord_sessions: List[Path] = []
    worker_sessions: List[Path] = []
    verdicts: List[str] = []
    prechecks: List[int] = []

    coord1_prompt = f"""You are the **Coordinator (Architect)** in a two-layer Space Bunny engineering architecture (workspace: `{ws}`).
Stay **fast, strategic, and lean**: synthesize the task specification below into a **concise, self-contained Worker Brief** (target 450–750 words; do NOT dump full source files or write complete patches yourself).
CRITICAL: The Executor Worker receives ONLY your brief (NOT the original specification below) and will read/edit/test files itself.
NOTE: `./public_check.sh` only covers ~20% shallow smoke cases — the real acceptance suite runs strict adversarial stress tests (concurrency/TSan/ASan/OOM fault injection/fuzzing/replay attacks). Make sure your brief clearly warns the Worker about deep invariants, forbidden ABI files, and edge cases to test beyond smoke tests!

Repository files:
{tree_str}

Task Specification:
---
{task_md}
---

Instructions:
1. Read at most 2–3 key header/contract files if needed to disambiguate exact symbols/types; delegate deep code archaeology and implementation to the Worker.
2. Produce a crisp, high-signal **Worker Brief** covering:
   - Exact scope, likely affected modules, and strictly immutable ABI/contract files
   - Every functional requirement, concurrency/memory/security invariant, and error-handling contract
   - Concrete verification guidance (`./public_check.sh` plus writing & running temporary deep stress tests covering edge cases, then deleting temp files inside `{ws}` only)."""

    s_c1 = log_dir / "coord1.jsonl"
    coord_sessions.append(s_c1)
    rc_c1, out_c1, _err_c1, _dt_c1 = run_pi_call(
        arm["coord"], arm["coord_thinking"], "read,ls,find,grep", ws, job_tmp, s_c1, coord1_prompt,
        read_only_ws=True, timeout_s=420,
    )
    brief_text = out_c1.strip()
    (log_dir / "brief.md").write_text(brief_text, encoding="utf-8")

    worker1_prompt = f"""You are the **Executor Worker** in a two-layer engineering agent system.
Your isolated workspace is `{ws}`. Implement ALL required fixes and invariants strictly following the Coordinator's brief below.

Coordinator Brief:
---
{brief_text}
---

Execution Rules:
- Read the relevant codebase thoroughly before editing; do NOT modify forbidden ABI/contract/hook headers.
- Do NOT stop at passing `./public_check.sh` (it only tests shallow happy paths). Write and run your own temporary stress/concurrency/edge-case tests (and run with ASan/UBSan/TSan for C11 tasks), then remove only the temporary files you created inside `{ws}` before finishing so `git status` stays clean.
- End with a concise summary of root causes found, files modified, and stress tests run."""

    s_w1 = log_dir / "worker1.jsonl"
    worker_sessions.append(s_w1)
    _rc_w1, out_w1, _err_w1, _dt_w1 = run_pi_call(
        arm["worker"], arm["worker_thinking"], "read,bash,edit,write", ws, job_tmp, s_w1, worker1_prompt,
        read_only_ws=False, timeout_s=1200, max_retries=1,
    )
    (log_dir / "worker1_out.md").write_text(out_w1.strip(), encoding="utf-8")
    last_worker_out = out_w1

    rework_count = 0
    for rev_idx in range(1, MAX_REWORKS + 2):
        pre = run_machine_precheck(ws, job_tmp)
        prechecks.append(pre["public_check_rc"])
        (log_dir / f"precheck{rev_idx}.json").write_text(json.dumps(pre, indent=2), encoding="utf-8")

        is_final_review = rev_idx > MAX_REWORKS
        coord_rev_prompt = f"""You are the **Coordinator** performing rigorous **Verification Round {rev_idx}** of the Worker's delivery in `{ws}`.
Remember: `./public_check.sh` ONLY tests shallow happy paths! You MUST audit the diff for subtle concurrency races, UAF/leaks on error/OOM rollback paths, lock ordering/critical-section violations, security/replay races, and immutable ABI/contract preservation.

Original Task Specification:
---
{task_md}
---

Automated Precheck:
- `./public_check.sh` exit code: {pre['public_check_rc']}
- Output tail:
```
{pre['public_check_tail']}
```
- `git status --short`:
```
{pre['git_status']}
```
- Placeholder scan: {pre['placeholders']}
- `git diff`:
```diff
{pre['git_diff_bounded']}
```

Worker Summary:
---
{last_worker_out.strip()[-1500:]}
---

Instructions:
- Inspect truncated files with `read` ONLY if strictly needed to verify a suspected defect.
- Keep your review concise (<= 300 words).
- If ALL requirements AND deep concurrency/memory/security invariants genuinely hold, end with:
  `VERDICT: ACCEPT`
- If ANY defect, missing edge case, race, leak, or ABI violation remains, end with:
  `VERDICT: REJECT`
  followed by a sharp, numbered list of exact defects and file/function pointers for the Worker to fix."""

        s_c = log_dir / f"coord_rev{rev_idx}.jsonl"
        coord_sessions.append(s_c)
        _rc_c, out_c, _err_c, _dt_c = run_pi_call(
            arm["coord"], arm["coord_thinking"], "read,ls,find,grep", ws, job_tmp, s_c, coord_rev_prompt,
            read_only_ws=True, timeout_s=360,
        )
        (log_dir / f"coord_rev{rev_idx}.md").write_text(out_c.strip(), encoding="utf-8")
        verdict = extract_verdict(out_c)
        verdicts.append(verdict)

        if verdict == "ACCEPT" or is_final_review:
            break

        rework_count += 1
        worker_rw_prompt = f"""You are the **Executor Worker** performing targeted **Rework Round {rework_count}** in `{ws}`.
The Coordinator REJECTED your previous delivery with the specific defects below.
Fix EVERY listed defect thoroughly without breaking previously passing behavior or immutable ABI/contract files, re-run `./public_check.sh` plus targeted stress tests, clean up temporary test files inside `{ws}`, and summarize your fixes.

Coordinator Rejection Feedback:
---
{out_c.strip()}
---"""
        s_w = log_dir / f"worker_rw{rework_count}.jsonl"
        worker_sessions.append(s_w)
        _rc_w, out_w, _err_w, _dt_w = run_pi_call(
            arm["worker"], arm["worker_thinking"], "read,bash,edit,write", ws, job_tmp, s_w, worker_rw_prompt,
            read_only_ws=False, timeout_s=900, max_retries=1,
        )
        (log_dir / f"worker_rw{rework_count}_out.md").write_text(out_w.strip(), encoding="utf-8")
        last_worker_out = out_w

    grade = run_external_grade(task_id, ws, logs_dir)

    u_coord = {"input": 0, "cacheRead": 0, "cacheWrite": 0, "output": 0, "turns": 0, "tool_calls": 0}
    for sf in coord_sessions:
        u = parse_session_usage(sf)
        for k in u_coord:
            u_coord[k] += u[k]

    u_worker = {"input": 0, "cacheRead": 0, "cacheWrite": 0, "output": 0, "turns": 0, "tool_calls": 0}
    for sf in worker_sessions:
        u = parse_session_usage(sf)
        for k in u_worker:
            u_worker[k] += u[k]

    coord_cost_usd = compute_cost_usd(arm["coord_price_key"], u_coord)
    worker_cost_usd = compute_cost_usd(arm["worker_price_key"], u_worker)
    total_cost_usd = coord_cost_usd + worker_cost_usd

    coord_tok_total = u_coord["input"] + u_coord["cacheRead"] + u_coord["cacheWrite"] + u_coord["output"]
    worker_tok_total = u_worker["input"] + u_worker["cacheRead"] + u_worker["cacheWrite"] + u_worker["output"]
    all_tok_total = coord_tok_total + worker_tok_total
    coord_tok_share = (coord_tok_total / all_tok_total) if all_tok_total > 0 else 0.0

    ok_status = "ok" if (rc_c1 == 0 and bool(brief_text) and u_worker["output"] > 0) else "error"

    result = {
        "status": ok_status,
        "arm_id": arm["id"],
        "arm_label": arm["label"],
        "coord_thinking": arm["coord_thinking"],
        "worker_thinking": arm["worker_thinking"],
        "task_id": task_id,
        "wall_s": round(time.time() - t_start, 2),
        "brief_chars": len(brief_text),
        "rework_count": rework_count,
        "verdicts": verdicts,
        "precheck_rcs": prechecks,
        "grade": grade,
        "usage": {
            "coord": u_coord,
            "worker": u_worker,
            "coord_total_tokens": coord_tok_total,
            "worker_total_tokens": worker_tok_total,
            "all_total_tokens": all_tok_total,
            "coord_token_share": round(coord_tok_share, 4),
        },
        "cost": {
            "coord_usd": round(coord_cost_usd, 6),
            "worker_usd": round(worker_cost_usd, 6),
            "total_usd": round(total_cost_usd, 6),
            "total_rmb": round(total_cost_usd * USD_TO_RMB, 4),
        },
    }
    res_path.write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"[DONE]  {arm['id']} / {task_id} -> {grade.get('passed','?')}/{grade.get('total',25)} "
        f"| rw={rework_count} | ${total_cost_usd:.4f} (¥{total_cost_usd*USD_TO_RMB:.2f}) | {result['wall_s']:.0f}s",
        flush=True,
    )
    return result


def main():
    parser = argparse.ArgumentParser(description="Space Bunny If-Line V3 Benchmark Harness")
    parser.add_argument("--workers", type=int, default=2, help="Parallel job concurrency")
    parser.add_argument("--arms", nargs="*", default=None, help="Filter arm IDs")
    parser.add_argument("--tasks", nargs="*", default=None, help="Filter task IDs")
    parser.add_argument("--runs-dir", type=Path, default=BASE_DIR / "runs", help="Isolated run workspace directory")
    parser.add_argument("--logs-dir", type=Path, default=BASE_DIR / "logs", help="Output logs directory")
    parser.add_argument("--force", action="store_true", help="Re-run even if valid cached result exists")
    args = parser.parse_args()

    args.logs_dir.mkdir(parents=True, exist_ok=True)
    args.runs_dir.mkdir(parents=True, exist_ok=True)

    selected_arms = [a for a in ARMS if not args.arms or a["id"] in args.arms]
    selected_tasks = [t for t in TASKS if not args.tasks or t in args.tasks]
    jobs = [(arm, tid) for tid in selected_tasks for arm in selected_arms]
    print(f"=== Space Bunny If-Line V3: {len(jobs)} runs (concurrency={args.workers}) ===", flush=True)

    t0 = time.time()
    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = {ex.submit(run_single, arm, tid, args.runs_dir, args.logs_dir, args.force): (arm["id"], tid) for arm, tid in jobs}
        for fut in concurrent.futures.as_completed(futs):
            aid, tid = futs[fut]
            try:
                results.append(fut.result())
            except Exception as e:
                print(f"[FAIL]  {aid} / {tid}: {e}", flush=True)

    print(f"=== ALL DONE in {time.time() - t0:.1f}s ({len(results)}/{len(jobs)} finished) ===", flush=True)


if __name__ == "__main__":
    main()

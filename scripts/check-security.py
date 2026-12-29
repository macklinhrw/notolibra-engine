#!/usr/bin/env python3
# Copyright 2026 The Notolibra Authors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Lean patch-parity and engine security invariant gate for notolibra-engine.

Zero external dependencies (Python 3 stdlib only). Fails non-zero on:
  1. Missing/extra/expired entries in patches/MANIFEST.toml vs patches/series
  2. Any byte-level drift between patches/*.patch and git diff HEAD in src +
     nested Chromium repositories (third_party/ffmpeg, third_party/angle, v8)
  3. Any undocumented modified file in those repositories
  4. Violations of core C++/ObjC++/GN engine security invariants
"""

from __future__ import annotations

import datetime
import os
import pathlib
import re
import subprocess
import sys

try:
    import tomllib  # Python 3.11+
except ImportError:  # pragma: no cover
    tomllib = None

ENGINE = pathlib.Path(__file__).resolve().parent.parent
PATCHES = ENGINE / "patches"
SERIES = PATCHES / "series"
MANIFEST = PATCHES / "MANIFEST.toml"
SRC = pathlib.Path(os.environ.get("NOTOLIBRA_CHROMIUM_SRC", ENGINE.parent))

DIFF_RE = re.compile(r"^diff --git a/(\S+) b/(\S+)$", re.M)
REPO_RE = re.compile(r"^Repo:\s*(\S+)\s*$", re.M)
REQUIRED_MANIFEST_KEYS = ("id", "path", "repo", "tier", "reason", "test")
DEFAULT_SCANNED_REPOS = ("src", "third_party/ffmpeg", "third_party/angle", "v8")


def parse_manifest_toml(path: pathlib.Path) -> list[dict]:
    raw = path.read_text(encoding="utf-8")
    if tomllib is not None:
        data = tomllib.loads(raw)
        return list(data.get("patch", []))
    # Minimal stdlib fallback parser for [[patch]] tables (Python < 3.11).
    entries: list[dict] = []
    current: dict | None = None
    for line in raw.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        if s == "[[patch]]":
            current = {}
            entries.append(current)
            continue
        if current is None or "=" not in s:
            continue
        k, v = [p.strip() for p in s.split("=", 1)]
        if v.startswith('"') and v.endswith('"'):
            current[k] = v[1:-1]
        elif v.isdigit():
            current[k] = int(v)
        else:
            current[k] = v
    return entries


def read_series() -> tuple[list[str], set[str]]:
    active: list[str] = []
    disabled: set[str] = set()
    for line in SERIES.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if not s:
            continue
        if s.startswith("# disabled:"):
            disabled.add(s.split(":", 1)[1].strip())
        elif not s.startswith("#"):
            active.append(s)
    return active, disabled


def git_run(repo_dir: pathlib.Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "-C", str(repo_dir), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def repo_path(repo_name: str) -> pathlib.Path:
    return SRC if repo_name in ("", "src") else SRC / repo_name


def check_patches_and_manifest(failures: list[str]) -> None:
    if not SERIES.exists():
        failures.append(f"missing {SERIES}")
        return
    if not MANIFEST.exists():
        failures.append(f"missing {MANIFEST}")
        return

    active, disabled = read_series()
    if len(active) != len(set(active)):
        failures.append("patches/series lists a patch more than once")

    on_disk = {str(p.relative_to(PATCHES)) for p in PATCHES.rglob("*.patch")}
    for rel in active:
        if rel not in on_disk:
            failures.append(f"patches/series lists missing file: {rel}")
    for rel in sorted(on_disk - (set(active) | disabled)):
        failures.append(f"unlisted patch file on disk: {rel}")

    entries = parse_manifest_toml(MANIFEST)
    by_path: dict[str, dict] = {}
    seen_ids: set[str] = set()
    today = datetime.date.today()

    for idx, entry in enumerate(entries):
        for key in REQUIRED_MANIFEST_KEYS:
            if key not in entry or entry[key] in ("", None):
                failures.append(f"MANIFEST.toml entry #{idx + 1} missing '{key}'")
        pid = str(entry.get("id", ""))
        if pid in seen_ids:
            failures.append(f"MANIFEST.toml duplicate patch id: {pid}")
        seen_ids.add(pid)
        tier = entry.get("tier")
        if not isinstance(tier, int) or tier not in (0, 1, 2, 3):
            failures.append(f"MANIFEST.toml patch '{pid}' invalid tier: {tier!r}")
        rel = str(entry.get("path", ""))
        if rel in by_path:
            failures.append(f"MANIFEST.toml duplicate path: {rel}")
        by_path[rel] = entry
        expires = entry.get("expires_on")
        if expires:
            try:
                exp_date = datetime.date.fromisoformat(str(expires))
                if today > exp_date:
                    failures.append(
                        f"MANIFEST.toml patch '{pid}' expired on {expires} (today {today})"
                    )
            except ValueError:
                failures.append(
                    f"MANIFEST.toml patch '{pid}' invalid expires_on date: {expires!r}"
                )

    for rel in active:
        if rel not in by_path:
            failures.append(f"active patch missing from MANIFEST.toml: {rel}")
    for rel in sorted(set(by_path) - set(active)):
        failures.append(f"MANIFEST.toml lists non-active patch: {rel}")

    # Track expected modified files per repo and verify 1:1 byte-exact diffs.
    expected_files: dict[str, set[str]] = {r: set() for r in DEFAULT_SCANNED_REPOS}

    for rel in active:
        patch_file = PATCHES / rel
        if not patch_file.exists():
            continue
        text = patch_file.read_text(encoding="utf-8")
        diff_idx = text.find("diff --git ")
        if diff_idx < 0:
            failures.append(f"{rel}: missing 'diff --git' body")
            continue
        header = text[:diff_idx]
        patch_diff = text[diff_idx:]
        m_repo = REPO_RE.search(header)
        repo_name = m_repo.group(1).strip("/") if m_repo else "src"
        manifest_entry = by_path.get(rel)
        if manifest_entry and manifest_entry.get("repo") != repo_name:
            failures.append(
                f"{rel}: MANIFEST.toml repo='{manifest_entry.get('repo')}' "
                f"disagrees with patch header repo='{repo_name}'"
            )
        files = [b for _, b in DIFF_RE.findall(patch_diff)]
        if len(files) != 1:
            failures.append(f"{rel}: modifies {len(files)} files (must be 1)")
            continue
        upstream_file = files[0]
        expected_files.setdefault(repo_name, set()).add(upstream_file)

        rdir = repo_path(repo_name)
        if not (rdir / ".git").exists():
            failures.append(f"{rel}: target git repo not found at {rdir}")
            continue
        actual = git_run(
            rdir, "diff", "--no-color", "--no-ext-diff", "HEAD", "--", upstream_file
        )
        if actual.returncode != 0:
            failures.append(f"{rel}: git diff failed in {repo_name}: {actual.stderr.strip()}")
            continue
        if actual.stdout != patch_diff:
            failures.append(
                f"{rel}: 1:1 byte-exact parity FAILED against {repo_name}/{upstream_file} "
                "(run scripts/patches.py refresh or revert drift)"
            )

    # Ensure zero undocumented modified files in Chromium src + nested repos.
    for repo_name, allowed in sorted(expected_files.items()):
        rdir = repo_path(repo_name)
        if not (rdir / ".git").exists():
            continue
        wt = git_run(rdir, "diff", "--name-only", "HEAD")
        if wt.returncode != 0:
            failures.append(f"git diff --name-only failed in {repo_name}")
            continue
        modified = {line.strip() for line in wt.stdout.splitlines() if line.strip()}
        undocumented = sorted(modified - allowed)
        for f in undocumented:
            failures.append(
                f"undocumented modification in {repo_name}/{f} (not covered by patches/series)"
            )


def strip_cpp_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def check_invariants(failures: list[str]) -> None:
    def read_rel(rel: str) -> str:
        p = ENGINE / rel
        if not p.exists():
            failures.append(f"invariant target missing: {rel}")
            return ""
        return p.read_text(encoding="utf-8")

    # 1. LBS-12: enable_ipc_fuzzer = false in common.gn; not re-enabled in official/release_test.
    common_gn = read_rel("build/args/common.gn")
    if not re.search(r"^\s*enable_ipc_fuzzer\s*=\s*false\b", common_gn, re.M):
        failures.append("LBS-12: build/args/common.gn must set enable_ipc_fuzzer = false")
    for cfg in ("build/args/official.gn", "build/args/release_test.gn"):
        cfg_txt = read_rel(cfg)
        if re.search(r"^\s*enable_ipc_fuzzer\s*=\s*true\b", cfg_txt, re.M):
            failures.append(f"LBS-12: {cfg} must not set enable_ipc_fuzzer = true")

    # 2. LBS-22: Engine-side quarantine in DownloadDelegate and PdfSaver.
    dl_cc = read_rel("engine/download_delegate.cc")
    q_mm = read_rel("engine/quarantine_mac.mm")
    pdf_cc = read_rel("engine/pdf.cc")
    if "GetQuarantineConnectionCallback" not in dl_cc:
        failures.append("LBS-22: download_delegate.cc missing GetQuarantineConnectionCallback")
    if "NSURLQuarantinePropertiesKey" not in q_mm or "com.apple.quarantine" not in q_mm:
        failures.append("LBS-22: quarantine_mac.mm missing macOS quarantine xattr enforcement")
    if "SECURITY_CHECK_FAILED" not in q_mm:
        failures.append("LBS-22: quarantine_mac.mm must fail closed with SECURITY_CHECK_FAILED")
    if "QuarantineFileMac(" not in pdf_cc:
        failures.append("LBS-22: pdf.cc PdfSaver::File::Close must call QuarantineFileMac()")

    # 3. LBS-15: Certificate Transparency enforced + CT log list updated.
    bc_cc = read_rel("engine/browser_client.cc")
    if "enforce_chrome_ct_policy = true" not in bc_cc:
        failures.append("LBS-15: browser_client.cc must set enforce_chrome_ct_policy = true")
    if "UpdateCtLogList(" not in bc_cc:
        failures.append("LBS-15: browser_client.cc must call UpdateCtLogList()")

    # 4. LBS-20: No CHECK_EQ(mojo::CreateDataPipe in pdf.cc, caps & CSP sandbox preserved.
    if re.search(r"CHECK_EQ\s*\(\s*mojo::CreateDataPipe", pdf_cc):
        failures.append("LBS-20: pdf.cc must not CHECK_EQ(mojo::CreateDataPipe(...))")
    if "CSPDirectiveName::Sandbox" not in pdf_cc or "kMaxPdfBytes" not in pdf_cc:
        failures.append("LBS-20: pdf.cc must preserve CSP sandbox and cap PDF bytes")

    # 5. ENG-20: No 'unsafe-eval' in NE_WORLD_APP CSP.
    rc_cc = strip_cpp_comments(read_rel("engine/renderer/renderer_client.cc"))
    if "'unsafe-eval'" in rc_cc:
        failures.append("ENG-20: renderer_client.cc must not allow 'unsafe-eval' in NE_WORLD_APP CSP")
    if "script-src 'none'" not in rc_cc:
        failures.append("ENG-20: renderer_client.cc must enforce script-src 'none' in NE_WORLD_APP CSP")

    # 6. LBS-18: WebUI GetWebUI() guard in tab.mm and scheme guard in frame_agent.cc.
    tab_mm = read_rel("engine/tab.mm")
    fa_cc = read_rel("engine/renderer/frame_agent.cc")
    if "GetWebUI()" not in tab_mm or "kChromeUIUntrustedScheme" not in tab_mm:
        failures.append("LBS-18: tab.mm missing GetWebUI() / restricted scheme guards")
    if "kJavaScriptScheme" not in tab_mm:
        failures.append("LBS-18: tab.mm Tab::Load must reject javascript: URLs")
    if "kChromeUIScheme" not in fa_cc or "kChromeDevToolsScheme" not in fa_cc:
        failures.append("LBS-18: renderer/frame_agent.cc missing WebUI/DevTools scheme guards")

    # 7. LBS-16: PermissionManager must never auto-grant STORAGE_ACCESS_GRANT /
    #    TOP_LEVEL_STORAGE_ACCESS / KEYBOARD_LOCK, and must key on (req, embed).
    ctx_cc = strip_cpp_comments(read_rel("engine/browser_context.cc"))
    m_def = re.search(
        r"PermissionManager::DefaultStatus\([^)]*\)\s*\{(.*?)return content::PermissionStatus::GRANTED;",
        ctx_cc,
        re.S,
    )
    if not m_def:
        failures.append("LBS-16: could not locate PermissionManager::DefaultStatus GRANTED block")
    else:
        granted_block = m_def.group(1)
        for forbidden in (
            "STORAGE_ACCESS_GRANT",
            "TOP_LEVEL_STORAGE_ACCESS",
            "KEYBOARD_LOCK",
        ):
            if forbidden in granted_block:
                failures.append(f"LBS-16: PermissionManager::DefaultStatus must not auto-grant {forbidden}")
    if "embedding_origin.Serialize()" not in ctx_cc:
        failures.append("LBS-16: PermissionManager must key decisions on (requesting_origin, embedding_origin)")
    tab_ui_mm = read_rel("engine/tab_ui.mm")
    if "IsMediaFrameStillValid" not in tab_ui_mm or "rfh->IsActive()" not in tab_ui_mm:
        failures.append("LBS-16: tab_ui.mm must re-verify active RenderFrameHost and origin in getUserMedia")

    # 8. LBS-17: External protocol dangerous macOS schemes blocked & no opaque unwrap for auth.
    ep_mm = read_rel("engine/external_protocol.mm")
    for scheme in ("ssh", "sftp", "telnet", "smb", "vnc", "x-man-page", "shortcuts", "javascript", "file"):
        if f'"{scheme}"' not in ep_mm:
            failures.append(f"LBS-17: external_protocol.mm kDeniedSchemes missing '{scheme}'")
    if "IsStillValidTarget(" not in ep_mm:
        failures.append("LBS-17: external_protocol.mm must re-verify active RenderFrameHost after async lookup")

    # 9. LBS-42: request_filter.cc uses base::Lock and IsValidHeaderValue.
    rf_cc = read_rel("engine/request_filter.cc")
    if "base::Lock" not in rf_cc or "std::atomic" in strip_cpp_comments(rf_cc):
        failures.append("LBS-42: request_filter.cc must guard filter globals with base::Lock (no dual atomics)")
    if "IsValidHeaderValue(" not in rf_cc:
        failures.append("LBS-42: request_filter.cc must validate mime_type with net::HttpUtil::IsValidHeaderValue")

    # Revocation and navigation protections.
    crlset = read_rel("engine/crlset.cc")
    for required in ("crx_file::Verify(", "VerifierResult::OK_FULL", "parsed->IsExpired()", "parsed->sequence() <= newest", "UpdateCRLSet("):
        if required not in crlset:
            failures.append(f"CRLSet verification missing {required}")
    client = read_rel("engine/browser_client.cc")
    if "CERT_STATUS_REVOKED" not in client or "InstallDocumentFilter(registry)" not in client:
        failures.append("Deny revoked certificates and install navigation filtering")
    if "WillRedirectRequest()" not in read_rel("engine/request_filter.cc") or "BlockDocument(url)" not in read_rel("engine/download_delegate.cc"):
        failures.append("Apply document checks to redirects and downloads")

    # 10. LBS-19 & ENG-18: Official builds refuse mock keychain & disallow unsafe switches.
    api_mm = read_rel("engine/api.mm")
    if "OFFICIAL_BUILD" not in api_mm or "IsAllowedExtraSwitch(" not in api_mm:
        failures.append("LBS-19/ENG-18: api.mm must refuse mock keychain in OFFICIAL_BUILD and allowlist argv switches")
    if "IsOtrProfileSentinel(" not in api_mm:
        failures.append("LBS-19: api.mm must support off-the-record and multi-profile isolation")

    # 11. LBS-13 & LBS-21: Upstream Chromium patch security invariants.
    rwhvm = (SRC / "content/browser/renderer_host/render_widget_host_view_mac.mm").read_text(encoding="utf-8")
    if "ns_view_->Destroy();" not in rwhvm:
        failures.append("LBS-13: render_widget_host_view_mac.mm must call ns_view_->Destroy() in ShutdownAndDisconnect")
    at_cc = (SRC / "media/filters/mac/audio_toolbox_audio_decoder.cc").read_text(encoding="utf-8")
    if "limits::kMaxChannels" not in at_cc or "limits::kMaxSampleRate" not in at_cc:
        failures.append("LBS-21: audio_toolbox_audio_decoder.cc must validate ASBD channels/frames/sample_rate")


def main() -> int:
    if not (SRC / ".gn").exists():
        print(f"FAIL: {SRC} is not a Chromium src checkout (set NOTOLIBRA_CHROMIUM_SRC)")
        return 1

    failures: list[str] = []
    pin = (ENGINE / "CHROMIUM_VERSION").read_text().strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){3}", pin):
        print("FAIL: invalid CHROMIUM_VERSION")
        return 1
    source = dict(line.split("=", 1) for line in (SRC / "chrome/VERSION").read_text().splitlines() if "=" in line)
    actual = ".".join(source.get(k, "") for k in ("MAJOR", "MINOR", "BUILD", "PATCH"))
    if actual != pin:
        failures.append(f"chrome/VERSION reports {actual}, expected {pin}")
    head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=SRC, text=True).strip()
    tag = subprocess.run(["git", "rev-parse", "--verify", f"refs/tags/{pin}^{{commit}}"],
                         cwd=SRC, text=True, capture_output=True)
    if tag.returncode or tag.stdout.strip() != head:
        failures.append(f"Chromium HEAD does not match tag {pin}. Run scripts/sync.")

    check_patches_and_manifest(failures)
    check_invariants(failures)

    if failures:
        for f in failures:
            print("FAIL:", f)
        print(f"\ncheck-security.py: {len(failures)} failure(s)")
        return 1

    active, _ = read_series()
    print(f"PASS: {len(active)} patches verified 1:1 byte-exact against MANIFEST.toml & Chromium tree; all engine security invariants satisfied.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""归档当前专项会话的运行报告、日志、类文件指纹与 Native 只读指纹。"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil

ROOT = Path(__file__).resolve().parents[2]


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--result", required=True)
    parser.add_argument("--crash", type=Path)
    parser.add_argument("--exit-after-presents", default="0")
    parser.add_argument("--startup-failure", action="store_true")
    parser.add_argument("--with-check", action="store_true")
    args = parser.parse_args()
    report = ROOT / "docs/p0-ui-device-capabilities.md"
    if args.startup_failure:
        if args.crash is None:
            raise RuntimeError("启动失败必须指定实际 crash report")
        run_id = "ui-startup-failure-" + args.crash.stem
    else:
        match = re.search(r"runId：`(ui-device-\d+)`", report.read_text(encoding="utf-8"))
        if match is None:
            raise RuntimeError("能力报告缺少真实 runId")
        run_id = match.group(1)
    output = ROOT / "mod/run/pathtracer" / run_id
    output.mkdir(parents=True, exist_ok=True)
    sources = [ROOT / "mod/run/logs/latest.log", ROOT / "mod/run/logs/debug.log"]
    if not args.startup_failure:
        sources.insert(0, report)
    if args.crash:
        sources.append(args.crash.resolve())
    records = []
    for source in sources:
        destination = output / source.name
        shutil.copyfile(source, destination)
        records.append({"source": str(source.relative_to(ROOT)), "archive": str(destination.relative_to(ROOT)), "sha256": digest(destination)})
    classes = ROOT / "mod/build/classes/java/client/com/minecraftpathtracer/client"
    fingerprints = {str(path.relative_to(ROOT)): digest(path)
                    for folder in [classes / "present", classes / "mixin", classes / "hook"]
                    for path in folder.rglob("*.class")}
    native = {str(path.relative_to(ROOT)): digest(path) for path in (ROOT / "native/build").glob("*.dll")}
    tasks = [":mod:check", ":mod:runClient"] if args.with_check else [":mod:runClient"]
    manifest = {"runId": run_id, "result": args.result, "minecraft": "26.3", "java": "25.0.2",
                "nativeLoaded": False, "command": tasks + ["-Ppt.capabilitiesOnly=true", "-Ppt.enabled=false",
                "-Ppt.terrain=false", "-Ppt.profiling=false", "-Ppt.capabilitiesExitAfterPresents=" + args.exit_after_presents,
                "--offline", "--console=plain"], "artifacts": records, "classFiles": fingerprints, "nativeDllReadOnlySha256": native}
    (output / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"runId": run_id, "result": args.result, "manifest": str(output / "manifest.json")}, ensure_ascii=False))


if __name__ == "__main__":
    main()

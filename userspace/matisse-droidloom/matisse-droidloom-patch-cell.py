#!/usr/bin/env python3
"""幂等修补 /etc/droidloom/cell.json，保留本机 PanVK 与快速 dexopt 覆盖。"""
import json
import os
import sys

CELL_PATH = "/etc/droidloom/cell.json"
DESIRED_OVERRIDES = [
    {
        "target": "/vendor/etc/init/droidloom-framework.rc",
        "source": "/usr/local/lib/droidloom/droidloom-framework.rc",
    },
    {
        "target": "/vendor/lib64/hw/vulkan.freedreno.so",
        "source": "/usr/local/lib/droidloom/vulkan.panfrost.so",
    },
]


def main() -> int:
    if not os.path.exists(CELL_PATH):
        return 0

    with open(CELL_PATH, "r", encoding="utf-8") as f:
        data = json.load(f)

    overrides = data.setdefault("android_file_overrides", [])
    changed = False

    for desired in DESIRED_OVERRIDES:
        # 仅在源文件存在时写入覆盖，避免破坏容器挂载
        if not os.path.exists(desired["source"]):
            print(f"[matisse-droidloom-patch-cell] 警告: 缺失源文件 {desired['source']}，跳过", file=sys.stderr)
            continue

        found = False
        for item in overrides:
            if item.get("target") == desired["target"]:
                found = True
                if item.get("source") != desired["source"]:
                    item["source"] = desired["source"]
                    changed = True
                break

        if not found:
            overrides.append({"source": desired["source"], "target": desired["target"]})
            changed = True

    if changed:
        tmp_path = CELL_PATH + ".tmp"
        with open(tmp_path, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2, ensure_ascii=False)
            f.write("\n")
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, CELL_PATH)
        print("[matisse-droidloom-patch-cell] 已更新 /etc/droidloom/cell.json")
    else:
        print("[matisse-droidloom-patch-cell] 覆盖项已就绪，无需修改")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

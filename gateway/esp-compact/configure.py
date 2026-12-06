import json
import os
from pathlib import Path


def main():
    config_path = Path(os.environ.get("OPENCLAW_CONFIG_PATH", Path.home() / ".openclaw" / "openclaw.json"))
    config = json.loads(config_path.read_text(encoding="utf-8"))
    entries = config["agents"]["entries"]
    if not isinstance(entries, dict) or "esp-agent" not in entries:
        raise RuntimeError("The dedicated esp-agent must already exist.")
    workspace = Path(entries["esp-agent"]["workspace"]).expanduser()
    path = workspace / "AGENTS.md"
    original = path.read_text(encoding="utf-8")
    begin = "<!-- M5Claw compact reply rules BEGIN -->"
    end = "<!-- M5Claw compact reply rules END -->"
    rules = Path(__file__).with_name("reply-rules.txt").read_text(encoding="utf-8").strip()
    block = f"{begin}\n{rules}\n{end}"
    if begin in original:
        start = original.index(begin)
        finish = original.index(end, start) + len(end)
        updated = original[:start] + block + original[finish:]
    else:
        updated = original.rstrip() + "\n\n" + block + "\n"
    temporary = path.with_name("AGENTS.md.compact.tmp")
    temporary.write_text(updated, encoding="utf-8")
    temporary.chmod(path.stat().st_mode & 0o777)
    temporary.replace(path)
    print("Updated only the esp-agent compact reply instruction block.")


if __name__ == "__main__":
    main()

Import("env")
import configparser
import os


def quote_build_flag(value):
    escaped = value.replace("\\", "\\\\").replace('"', '\\"')
    return f'\\"{escaped}\\"'


project_dir = env.subst("$PROJECT_DIR")
config_file = os.path.join(project_dir, "user_config.ini")

if not os.path.exists(config_file):
    print("[M5Claw] No user_config.ini found, skipping build-time config")
else:
    print(f"[M5Claw] Loading config from {config_file}")
    cp = configparser.ConfigParser()
    cp.read(config_file, encoding="utf-8")

    mapping = {
        "wifi_ssid": "USER_WIFI_SSID",
        "wifi_pass": "USER_WIFI_PASS",
        "gateway_uri": "USER_GATEWAY_URI",
        "gateway_token": "USER_GATEWAY_TOKEN",
        "setup_code": "USER_SETUP_CODE",
        "session_key": "USER_SESSION_KEY",
        "city": "USER_CITY",
    }

    flags = []
    for ini_key, macro_name in mapping.items():
        val = cp.get("user", ini_key, fallback="").strip()
        if val:
            flags.append(f"-D{macro_name}={quote_build_flag(val)}")
            is_secret = any(k in ini_key for k in ("key", "token", "pass", "code")) and ini_key != "session_key"
            display = f"[{len(val)} chars]" if is_secret else val
            print(f"  {ini_key} = {display}")

    if flags:
        env.Append(BUILD_FLAGS=flags)
        print(f"[M5Claw] Injected {len(flags)} config values")

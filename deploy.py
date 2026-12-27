import ftplib
import io
import json
import os
import re
import socket
import sys
import time
import urllib.request

BASE = os.path.dirname(os.path.abspath(__file__))

HOST = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("PS5_HOST", "").strip()
if not HOST:
    print("Usage: python deploy.py <PS5_IP>  (or set PS5_HOST env var)")
    sys.exit(1)

def read_app_version():
    cfg_h = os.path.join(BASE, "src", "config.h")
    try:
        with open(cfg_h, "r", encoding="utf-8") as fp:
            m = re.search(r'#define\s+SMS_VERSION\s+"([^"]+)"', fp.read())
            if m:
                return "v" + m.group(1)
    except OSError:
        pass
    return "v1.2.7"

PARAM_JSON = {
    "titleId": "SMSV00001",
    "applicationCategoryType": 65536,
    "deeplinkUri": "http://127.0.0.1:8089/",
    "localizedParameters": {
        "defaultLanguage": "en-US",
        "en-US": {
            "titleName": "Save My Saves"
        }
    }
}

ELF_NAME = "Save-My-Saves.elf"
PLDMGR_DIR = "/data/pldmgr/payloads/local/save-my-saves"
OLD_PLDMGR_DIR = "/data/pldmgr/payloads/local/savemysave"

def ftp_rm_old_dir(f, path):
    lines = []
    try:
        f.retrlines("LIST " + path, lines.append)
    except Exception:
        return
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) < 9:
            continue
        name = parts[8].strip()
        if name in (".", ".."):
            continue
        try:
            f.sendcmd("DELE " + path + "/" + name)
        except Exception:
            pass
    try:
        f.sendcmd("RMD " + path)
    except Exception:
        pass

def ftp_upload():
    f = ftplib.FTP()
    f.connect(HOST, 2121, timeout=10)
    f.login()
    for d in ("/user/app/SMSV00001", "/user/app/SMSV00001/sce_sys",
              PLDMGR_DIR, "/data/savemysave"):
        try:
            f.mkd(d)
        except Exception:
            pass
    f.storbinary("STOR /user/app/SMSV00001/sce_sys/param.json",
                 io.BytesIO(json.dumps(PARAM_JSON, indent=4).encode("utf-8")))
    with open(os.path.join(BASE, "assets", "icon0.png"), "rb") as fp:
        f.storbinary("STOR /user/app/SMSV00001/sce_sys/icon0.png", fp, 65536)
    with open(os.path.join(BASE, ELF_NAME), "rb") as fp:
        f.storbinary(f"STOR {PLDMGR_DIR}/{ELF_NAME}", fp, 65536)
    meta = {
        "filename": ELF_NAME,
        "name": "Save My Saves",
        "version": read_app_version(),
        "category": "Files & Saves",
        "description": "Sync PS5 & PS4 saves with Google Drive",
        "origin_detail": "local:save-my-saves",
        "schema": 2,
        "installed_at": time.strftime("%Y-%m-%dT%H%M%S%z"),
        "kind": "local",
        "origin": "ftp"
    }
    f.storbinary(f"STOR {PLDMGR_DIR}/meta.json",
                 io.BytesIO(json.dumps(meta, indent=4).encode("utf-8")))

    # Migrate old local/savemysave folder and autoload.txt entry cleanly
    ftp_rm_old_dir(f, OLD_PLDMGR_DIR)
    try:
        buf = io.BytesIO()
        f.retrbinary("RETR /data/pldmgr/autoload.txt", buf.write)
        txt = buf.getvalue().decode("utf-8", "replace")
        if "local/savemysave" in txt:
            new_txt = txt.replace("local/savemysave", "local/save-my-saves")
            f.storbinary("STOR /data/pldmgr/autoload.txt", io.BytesIO(new_txt.encode("utf-8")))
            print("[OK] autoload.txt updated to local/save-my-saves")
    except Exception:
        pass

    f.quit()
    print("[OK] FTP deploy completed")

def send_elf(path, wait=3.0):
    with open(path, "rb") as fp:
        data = fp.read()
    s = socket.create_connection((HOST, 9021), timeout=10)
    s.sendall(data)
    s.shutdown(socket.SHUT_WR)
    s.settimeout(wait)
    out = b""
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            out += c
    except socket.timeout:
        pass
    s.close()
    return out.decode("utf-8", "replace")

if __name__ == "__main__":
    ftp_upload()
    print("[START DAEMON]", send_elf(os.path.join(BASE, ELF_NAME), 2.5).strip())
    time.sleep(0.5)
    try:
        resp = urllib.request.urlopen(f"http://{HOST}:8089/api/state", timeout=5).read().decode("utf-8", "replace")
        print("[API STATE]", resp)
    except Exception as e:
        print(f"[INFO] Could not query LAN /api/state (expected if bind_loopback_only=true): {e}")

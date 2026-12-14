#!/usr/bin/env python3
"""아스타에게 사진 한 장을 보여 준다. 아스타는 그것을 보고 기기의 소리로 답한다.

    bash voice/show.sh <사진> ["같이 건네는 말"]
    bash voice/show.sh --dry <사진>          사진만 손질해 보고 (어디에 놓이는지 알려 준다) 보내지 않는다

하는 일: 사진을 긴 변 1000점의 JPEG 로 줄이고 메타데이터(찍은 곳, 기기)를 뗀 뒤, 브레인이 도는 기계의 voice/.show/ 에 놓고
daijin/show 로 파일 이름과 말을 알린다. 브레인이 다른 기계(서버)에 있으면 secrets 의 SELF_SYNC_FROM=user@host 로 옮긴다
(그쪽 저장소는 ~/esp32-iot 에 있다고 본다: backup.sh, offline-mode.sh 와 같다). 없으면 이 기계의 voice/.show/ 에 놓는다.

아스타에게는 카메라가 없다. 이 한 장만 보이고, 그 사실도 같이 전해진다 (daijin_mqtt.SHOW_NOTE).
사진은 대화와 같은 길(Claude)로 모델에 들어간다. 예비 엔진(local)은 볼 수 없어서 못 본다고 말한다.
"""
import json, os, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

def prepare(src, out):
    """src 를 메타데이터 없는 JPEG 로. HEIC 는 sips 로 먼저 푼다 (macOS)."""
    from PIL import Image, ImageOps
    tmp = None
    if src.lower().endswith((".heic", ".heif")):
        tmp = out + ".src.jpg"
        subprocess.run(["sips", "-s", "format", "jpeg", "-s", "formatOptions", "95", src, "--out", tmp], check=True, capture_output=True)
        src = tmp
    try:
        im = ImageOps.exif_transpose(Image.open(src)).convert("RGB")
        im.thumbnail((1000, 1000), Image.LANCZOS)
        clean = Image.new("RGB", im.size); clean.paste(im)       # 새 그림에 옮겨 담는다: 메타데이터가 따라오지 않는다
        clean.save(out, "JPEG", quality=85, optimize=True)
    finally:
        if tmp and os.path.exists(tmp): os.remove(tmp)
    return clean.size

def main(argv):
    dry = "--dry" in argv
    args = [a for a in argv if a != "--dry"]
    if not args or not os.path.isfile(args[0]):
        print(__doc__.strip().split("\n\n")[1]); return 2
    say = args[1] if len(args) > 1 else ""
    from daijin_common import sec
    name = time.strftime("show-%Y%m%d-%H%M%S.jpg")
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, name)
        w, h = prepare(args[0], out)
        print(f"사진: {w} x {h}, {os.path.getsize(out) // 1024} KB (메타데이터 없음)")
        host = sec("SELF_SYNC_FROM")
        where = f"{host}:esp32-iot/voice/.show/{name}" if host else os.path.join(HERE, ".show", name)
        if dry:
            print(f"보내지 않음 (--dry). 놓일 자리: {'서버의 ' if host else ''}voice/.show/{name}"); return 0
        if host:
            subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", host, "mkdir -p esp32-iot/voice/.show && chmod 700 esp32-iot/voice/.show"], check=True)
            subprocess.run(["scp", "-q", "-o", "BatchMode=yes", out, where], check=True)
        else:
            os.makedirs(os.path.dirname(where), exist_ok=True); os.replace(out, where)
    import nodectl
    b = nodectl.Broker()
    try:
        ok = b.publish("daijin/show", json.dumps({"file": name, "say": say}, ensure_ascii=False))
    finally:
        b.close()
    print(f"OK: 아스타에게 보여 줌 ({name})" + (f'  "{say}"' if say else "") if ok else "FAIL: 브로커 전송 실패")
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/bin/bash
# 올리기 전 점검: 보드 없이 맥에서 볼 수 있는 것만 본다. 단위 시험 → 스케치마다 빌드 → 플래시에 남은 자리.
# 사용: bash sketches/preflight.sh                전부 (daijin 과 노드 전부. 빌드 하나에 1분쯤)
#       bash sketches/preflight.sh daijin         그 대상만 빌드 (dev1|dev2|daijin)
#       EXTRA_FLAGS=-DBROKER_TEST_CLOUD_DOWN bash sketches/preflight.sh daijin    시험 빌드의 플래그를 같이 준다 (ota.sh 와 같다)
#       bash sketches/preflight.sh --quick        단위 시험만 (ota.sh 가 올리기 전에 스스로 부른다. 건너뛰려면 SKIP_PREFLIGHT=1)
# 여기서 못 보는 것: 마이크, 스피커, TLS, 힙, 와이파이처럼 보드 위에서만 드러나는 것. 그건 시험용 보드에서 따로 본다.
# 공유 헤더(ota.h 등)를 고치면 두 스케치가 다 바뀌니, 한쪽만 올릴 때도 인자 없이 전부 돌려 볼 것.
set -o pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"; REPO="$(dirname "$HERE")"; VOICE="$REPO/voice"
WARN_PCT="${FLASH_WARN:-95}"                      # 이만큼 차면 알린다. 넘치면(100%) 빌드가 스스로 실패한다
SIZES="$(git -C "$REPO" rev-parse --git-dir 2>/dev/null)/preflight-sizes"      # 지난번 크기 (저장소에 안 들어가는 자리)
QUICK=""; ONLY=""
case "${1:-}" in --quick) QUICK=1;; "") ;; *) ONLY="$1";; esac
fail=0

echo "단위 시험"
PY="$(bash "$VOICE/py.sh")"
if out="$(cd "$VOICE" && "$PY" -m unittest discover -s tests 2>&1)"; then echo "  $(echo "$out" | grep -E '^Ran ' | tail -1), 통과"
else echo "$out" | grep -E "^(FAIL|ERROR): |^[A-Za-z]*Error: |^Ran |^FAILED" | sed 's/^/  /' | cut -c1-300; echo "  실패 (전체 출력: cd voice && $PY -m unittest discover -s tests)"; fail=1; fi
[ -n "$QUICK" ] && exit $fail

build() {   # 이름, 스케치, 보드 옵션, 플래그
  local name="$1" sketch="$2" opts="$3" flags="$4" out; out="$(mktemp -d)"
  local args=(compile --fqbn esp32:esp32:esp32s3 --build-property "compiler.cpp.extra_flags=-DFW_VERSION=\"preflight\" $flags ${EXTRA_FLAGS:-}" --output-dir "$out" --json)
  [ -n "$opts" ] && args+=(--board-options "$opts")
  arduino-cli "${args[@]}" "$HERE/$sketch" > "$out/result.json" 2>/dev/null
  python3 - "$out/result.json" "$name" "$SIZES" "$WARN_PCT" <<'PY'
import json, os, sys
path, name, sizes_path, warn = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
try: d = json.load(open(path))
except ValueError: print(f"  {name}: 빌드 결과를 읽지 못했다"); sys.exit(1)
if not d.get("success"):
    err = (d.get("compiler_err") or "").strip().splitlines()
    print(f"  {name}: 빌드 실패"); print("\n".join("    " + l for l in err[-15:])); sys.exit(1)
text = next(s for s in d["builder_result"]["executable_sections_size"] if s["name"] == "text")
size, cap = text["size"], text["max_size"]; pct = 100.0 * size / cap
try: old = json.load(open(sizes_path))
except (OSError, ValueError): old = {}
delta = f", 지난번보다 {size - old[name]:+,}B" if name in old and old[name] != size else ""
note = f"  <-- {warn:.0f}% 를 넘었다: 큰 기능을 넣기 전에 파티션을 넓힐 것" if pct >= warn else ""
print(f"  {name}: 빌드 통과, 플래시 {pct:.1f}% ({size:,} / {cap:,}B, 남은 자리 {(cap - size) // 1024}KB{delta}){note}")
old[name] = size
if os.path.isdir(os.path.dirname(sizes_path)): json.dump(old, open(sizes_path, "w"))
PY
  local rc=$?; rm -rf "$out"; return $rc
}

echo "빌드"
NODES="$(python3 "$VOICE/nodes.py" ids 2>/dev/null | tr ',' ' ')"
for t in daijin $NODES; do
  [ -n "$ONLY" ] && [ "$ONLY" != "$t" ] && continue
  if [ "$t" = daijin ]; then build daijin 14-daijin CDCOnBoot=cdc,PSRAM=opi "" || fail=1
  else build "$t" 15-home-node "" "-DNODE_NAME=\"$t\" $(python3 "$VOICE/nodes.py" flash "$t")" || fail=1; fi
done
[ $fail = 0 ] && echo "점검 통과" || echo "점검 실패: 올리지 말 것"
exit $fail

#!/bin/bash
# 아스타에게 사진 한 장을 보여 준다. 실제 일은 show.py 가 한다.
# 사용법: bash show.sh <사진> ["같이 건네는 말"]     (--dry: 사진만 손질해 보고 보내지 않는다)
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "$(bash "$D/py.sh")" "$D/show.py" "$@"

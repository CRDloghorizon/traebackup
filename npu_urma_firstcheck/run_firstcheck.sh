#!/usr/bin/env bash
# First-check driver for the TENT npu_urma backend (run on a 950/960 NPU host).
#
# It builds hcomm_probe.cpp, dumps the driver state the backend depends on,
# runs a device<->device pair and a device<->host pair, and prints a verdict
# for every item of the "真机首验清单".
#
# Item mapping:
#   [ITEM1] host/device one-sided read/write with directed payload checks
#   [ITEM2] memory registered after the channel is READY (visibility)
#   [ITEM3] HcommChannelGetStatus timing/status codes, listen port range
#   [ITEM4] HcommEndpointGetListenPort, exchangeAllMems exposure
#   [ITEM5] EID byte-6 decoding and scale-out mask
#   [ITEM6] dcmiv2_* / dsmi(62,3) signatures and struct layouts
#   [ITEM7] cancellation semantics with thread == 0
#
# Usage:
#   ./run_firstcheck.sh [--device 0] [--server-device N] [--client-device N]
#                       [--client-host IP] [--hcomm-inc DIR]... [--hcomm-lib DIR]
#                       [--probe BINARY] [--skip-build] [--skip-pairs]
#
# A channel needs two distinct endpoints: hcomm does not support a same-card
# self-loopback channel, so the server and the client must use different
# devices (--server-device / --client-device) or run on different machines.
# Defaults are device 0 on both sides, which is expected to fail; the script
# warns about it. For a real two-machine run, start the server probe on one
# machine and the client probe on the other by hand; --client-host only
# selects the address the client dials for the rendezvous.
#
# --hcomm-inc may be repeated. The hcomm headers are usually installed in
# their own subdirectory (for example
# /usr/local/Ascend/cann-9.3.0/aarch64-linux/include/hcomm) while
# hcomm_primitives.h pulls acl/acl_rt.h and securec.h from the toolkit include
# root, so both directories are needed. Without --hcomm-inc the script reads
# the CANN environment exported by set_env.sh (ASCEND_HOME_PATH,
# ASCEND_TOOLKIT_HOME, ASCEND_OPP_PATH, ...) first, so an installation under a
# custom prefix is used instead of a stale system CANN, then searches the
# usual locations, and adds the include root that contains acl/acl_rt.h
# automatically.
#
# --probe reuses an already built hcomm_probe binary and skips the build.
#
# Environment overrides: HCOMM_INC (single dir), HCOMM_LIB, DEV_ID.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEV_ID="${DEV_ID:-0}"
SERVER_DEV=""
CLIENT_DEV=""
CLIENT_HOST="127.0.0.1"
HCOMM_INCS=()
[[ -n "${HCOMM_INC:-}" ]] && HCOMM_INCS+=("${HCOMM_INC}")
HCOMM_LIB="${HCOMM_LIB:-}"
PROBE_OVERRIDE=""
SKIP_BUILD=0
SKIP_PAIRS=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --device) DEV_ID="$2"; shift 2 ;;
    --server-device) SERVER_DEV="$2"; shift 2 ;;
    --client-device) CLIENT_DEV="$2"; shift 2 ;;
    --client-host) CLIENT_HOST="$2"; shift 2 ;;
    --hcomm-inc) HCOMM_INCS+=("$2"); shift 2 ;;
    --hcomm-lib) HCOMM_LIB="$2"; shift 2 ;;
    --probe) PROBE_OVERRIDE="$2"; shift 2 ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --skip-pairs) SKIP_PAIRS=1; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

OUT="${SCRIPT_DIR}/firstcheck_$(date +%Y%m%d_%H%M%S)"
mkdir -p "$OUT"
echo "report directory: $OUT"

[[ -z "${SERVER_DEV}" ]] && SERVER_DEV="${DEV_ID}"
[[ -z "${CLIENT_DEV}" ]] && CLIENT_DEV="${DEV_ID}"
echo "server device: ${SERVER_DEV}  client device: ${CLIENT_DEV}  client host: ${CLIENT_HOST}"
if [[ "${SERVER_DEV}" == "${CLIENT_DEV}" && "${CLIENT_HOST}" == "127.0.0.1" ]]; then
  echo "WARNING: server and client use the same device on the same host." >&2
  echo "         hcomm does not support a same-card self-loopback channel;" >&2
  echo "         pass --server-device/--client-device (two cards) or" >&2
  echo "         --client-host (two machines)." >&2
fi

# Backstop so a stuck hcomm call can never block the whole run. The probe has
# its own watchdog (PROBE_WATCHDOG_SEC, default 180); this outer limit must be
# larger than that.
PROBE_TIMEOUT_SEC="${PROBE_TIMEOUT_SEC:-240}"

run_probe() {
  if command -v timeout >/dev/null 2>&1; then
    timeout "${PROBE_TIMEOUT_SEC}" "$@"
  else
    "$@"
  fi
}

# --------------------------------------------------------------------------
# 1. environment
# --------------------------------------------------------------------------
{
  echo "== uname =="; uname -a
  echo "== date =="; date
  echo "== ASCEND_RT_VISIBLE_DEVICES =="; echo "${ASCEND_RT_VISIBLE_DEVICES:-<unset>}"
  echo "== HCCL_COMM_PORT_RANGE =="; echo "${HCCL_COMM_PORT_RANGE:-<unset>}"
  echo "== CANN env =="; echo "ASCEND_HOME_PATH=${ASCEND_HOME_PATH:-<unset>}"
  echo "ASCEND_TOOLKIT_HOME=${ASCEND_TOOLKIT_HOME:-<unset>}"
  echo "ASCEND_OPP_PATH=${ASCEND_OPP_PATH:-<unset>}"
  echo "ASCEND_AICPU_PATH=${ASCEND_AICPU_PATH:-<unset>}"
  echo "HCOMM_ROOT=${HCOMM_ROOT:-<unset>}"
  echo "== npu-smi =="; (command -v npu-smi >/dev/null && npu-smi info) || echo "<npu-smi missing>"
  echo "== hccn.conf =="; (head -n 40 /etc/hccn.conf 2>/dev/null) || echo "<no /etc/hccn.conf>"
  echo "== urma_admin show =="; (/usr/local/sbin/urma_admin show 2>&1 || urma_admin show 2>&1) || echo "<urma_admin missing>"
  echo "== hccn_tool link =="; (command -v hccn_tool >/dev/null && hccn_tool -i "${DEV_ID}" -link -g) || echo "<hccn_tool missing>"
  echo "== hccn_tool ip =="; (command -v hccn_tool >/dev/null && hccn_tool -i "${DEV_ID}" -ip -g) || echo "<hccn_tool missing>"
  echo "== listening sockets =="; (ss -ltnp 2>/dev/null | head -n 40) || echo "<ss missing>"
  echo "== libs =="; ls -l /usr/local/Ascend/driver/lib64/driver/libdrvdsmi_host.so 2>/dev/null; ldconfig -p 2>/dev/null | grep -E "libdcmi|libacl_rt|libhcomm" || true
} > "${OUT}/00_environment.log" 2>&1

# --------------------------------------------------------------------------
# 2. locate hcomm and build the probe
# --------------------------------------------------------------------------
add_include() {
  local dir="$1"
  [[ -d "${dir}" ]] || return 0
  local existing
  for existing in "${HCOMM_INCS[@]:-}"; do
    [[ "${existing}" == "${dir}" ]] && return 0
  done
  HCOMM_INCS+=("${dir}")
}

# Roots exported by the CANN set_env.sh. The user may install CANN under a
# custom prefix (not /usr/local/Ascend), so these are searched first and the
# default locations are only a fallback.
HCOMM_ROOTS=()
[[ -n "${HCOMM_ROOT:-}" ]] && HCOMM_ROOTS+=("${HCOMM_ROOT}")
for hcomm_env_var in ASCEND_HOME_PATH ASCEND_TOOLKIT_HOME \
                     ASCEND_CANN_PACKAGE_PATH ASCEND_AICPU_PATH; do
  hcomm_env_val="$(printenv "${hcomm_env_var}" 2>/dev/null)"
  [[ -n "${hcomm_env_val}" ]] && HCOMM_ROOTS+=("${hcomm_env_val}")
done
if [[ -n "${ASCEND_OPP_PATH:-}" ]]; then
  HCOMM_ROOTS+=("$(dirname "${ASCEND_OPP_PATH}")")
fi
HCOMM_ROOTS+=(/usr/local/Ascend/cann
              /usr/local/Ascend/latest
              /usr/local/Ascend/ascend-toolkit/latest
              /usr/local/Ascend/hcomm
              /usr/local/hcomm)
for root in /usr/local/Ascend/cann-* /usr/local/Ascend/ascend-toolkit/*; do
  [[ -d "${root}" ]] && HCOMM_ROOTS+=("${root}")
done

hcomm_include_candidates() {
  local root="$1"
  local suffix
  for suffix in include/hcomm aarch64-linux/include/hcomm \
                x86_64-linux/include/hcomm cann/include/hcomm \
                cann/aarch64-linux/include/hcomm \
                cann/x86_64-linux/include/hcomm include \
                aarch64-linux/include x86_64-linux/include hcomm/include; do
    printf '%s\n' "${root}/${suffix}"
  done
}

# The probe uses HcommChannelGetRemoteMems; require a header that declares it
# when possible so a stale system CANN cannot shadow the installed hcomm.
has_probe_api() {
  local dir="$1"
  [[ -f "${dir}/hcomm_res.h" ]] || return 1
  grep -q "HcommChannelGetRemoteMems" "${dir}/hcomm_channel.h" 2>/dev/null
}

if [[ ${#HCOMM_INCS[@]} -eq 0 ]]; then
  fallback_hcomm_include=""
  for root in "${HCOMM_ROOTS[@]:-}"; do
    [[ -n "${root}" ]] || continue
    while IFS= read -r candidate; do
      [[ -f "${candidate}/hcomm_res.h" ]] || continue
      if has_probe_api "${candidate}"; then
        add_include "${candidate}"
        break
      fi
      if [[ -z "${fallback_hcomm_include}" ]]; then
        fallback_hcomm_include="${candidate}"
      fi
    done < <(hcomm_include_candidates "${root}")
    [[ ${#HCOMM_INCS[@]} -gt 0 ]] && break
  done
  if [[ ${#HCOMM_INCS[@]} -eq 0 && -n "${fallback_hcomm_include}" ]]; then
    add_include "${fallback_hcomm_include}"
  fi
fi

if [[ ${#HCOMM_INCS[@]} -eq 0 ]]; then
  FIND_ROOTS=()
  for root in /usr/local/Ascend /usr/local/hcomm /opt /usr/include \
              "${HCOMM_ROOTS[@]:-}"; do
    [[ -n "${root}" && -d "${root}" ]] && FIND_ROOTS+=("${root}")
  done
  if [[ ${#FIND_ROOTS[@]} -gt 0 ]]; then
    found="$(find "${FIND_ROOTS[@]}" -name hcomm_res.h 2>/dev/null |
             head -n 1)"
    if [[ -n "${found}" ]]; then add_include "$(dirname "${found}")"; fi
  fi
fi

# hcomm_primitives.h includes acl/acl_rt.h and securec.h, which live in the
# toolkit include root rather than next to the hcomm headers.
for dir in "${HCOMM_INCS[@]:-}"; do
  [[ -n "${dir}" ]] || continue
  parent="$(dirname "${dir}")"
  if [[ -f "${parent}/acl/acl_rt.h" ]]; then add_include "${parent}"; fi
done
for root in "${HCOMM_ROOTS[@]:-}"; do
  [[ -n "${root}" ]] || continue
  for suffix in include aarch64-linux/include x86_64-linux/include \
                cann/include cann/aarch64-linux/include \
                cann/x86_64-linux/include; do
    candidate="${root}/${suffix}"
    if [[ -f "${candidate}/acl/acl_rt.h" ]]; then add_include "${candidate}"; fi
  done
done
for candidate in /usr/local/Ascend/cann-*/aarch64-linux/include \
                 /usr/local/Ascend/ascend-toolkit/latest/include \
                 /usr/local/Ascend/ascend-toolkit/latest/aarch64-linux/include; do
  if [[ -f "${candidate}/acl/acl_rt.h" ]]; then add_include "${candidate}"; fi
done

if [[ -z "${HCOMM_LIB}" ]]; then
  HCOMM_LIB_CANDIDATES=()
  for root in "${HCOMM_ROOTS[@]:-}"; do
    [[ -n "${root}" ]] || continue
    for suffix in lib64 aarch64-linux/lib64 x86_64-linux/lib64 \
                  cann/lib64 cann/aarch64-linux/lib64 cann/x86_64-linux/lib64 \
                  hcomm/lib64; do
      HCOMM_LIB_CANDIDATES+=("${root}/${suffix}")
    done
  done
  for candidate in "${HCOMM_LIB_CANDIDATES[@]:-}" \
                   /usr/lib64 /usr/local/lib64; do
    [[ -n "${candidate}" ]] || continue
    if ls "${candidate}"/libhcomm.so* >/dev/null 2>&1; then
      HCOMM_LIB="${candidate}"
      break
    fi
  done
fi
if [[ -z "${HCOMM_LIB}" ]]; then
  for candidate in /usr/local/Ascend/cann-*/aarch64-linux/lib64 \
                   /usr/local/Ascend/ascend-toolkit/latest/lib64 \
                   /usr/local/Ascend/hcomm/lib64 /usr/lib64 /usr/local/lib64; do
    if ls "${candidate}"/libhcomm.so* >/dev/null 2>&1; then
      HCOMM_LIB="${candidate}"
      break
    fi
  done
fi

# securec.h inlines memset_s, so the probe needs libc_sec at link time.
SEC_LIB_DIR=""
SEC_LIB_CANDIDATES=()
[[ -n "${HCOMM_LIB:-}" ]] && SEC_LIB_CANDIDATES+=("${HCOMM_LIB}")
for root in "${HCOMM_ROOTS[@]:-}"; do
  [[ -n "${root}" ]] || continue
  for suffix in lib64 aarch64-linux/lib64 x86_64-linux/lib64 \
                cann/lib64 cann/aarch64-linux/lib64 cann/x86_64-linux/lib64; do
    SEC_LIB_CANDIDATES+=("${root}/${suffix}")
  done
done
for candidate in "${SEC_LIB_CANDIDATES[@]:-}" \
                 /usr/local/Ascend/driver/lib64 /usr/lib64 /usr/local/lib64; do
  [[ -n "${candidate}" ]] || continue
  if ls "${candidate}"/libc_sec.so* >/dev/null 2>&1; then
    SEC_LIB_DIR="${candidate}"
    break
  fi
done
if [[ -z "${SEC_LIB_DIR}" ]]; then
  for candidate in /usr/local/Ascend/cann-*/aarch64-linux/lib64 \
                   /usr/local/Ascend/ascend-toolkit/latest/lib64; do
    [[ -n "${candidate}" ]] || continue
    if ls "${candidate}"/libc_sec.so* >/dev/null 2>&1; then
      SEC_LIB_DIR="${candidate}"
      break
    fi
  done
fi

if [[ ${#HCOMM_INCS[@]} -eq 0 ]]; then
  echo "hcomm include: <not found>"
else
  for dir in "${HCOMM_INCS[@]}"; do echo "hcomm include: ${dir}"; done
fi
echo "hcomm lib dir: ${HCOMM_LIB:-<not found>}"
echo "securec lib dir: ${SEC_LIB_DIR:-<not found>}"
if [[ -z "${SEC_LIB_DIR}" ]]; then
  echo "WARNING: libc_sec.so not found; add -L<dir> for it if the link fails" >&2
fi
if [[ -n "${HCOMM_LIB}" ]]; then
  export LD_LIBRARY_PATH="${HCOMM_LIB}:${LD_LIBRARY_PATH:-}"
fi
if [[ -n "${SEC_LIB_DIR}" ]]; then
  export LD_LIBRARY_PATH="${SEC_LIB_DIR}:${LD_LIBRARY_PATH:-}"
fi

PROBE="${OUT}/hcomm_probe"
if [[ -n "${PROBE_OVERRIDE}" ]]; then
  if [[ ! -x "${PROBE_OVERRIDE}" ]]; then
    echo "ERROR: --probe binary is not executable: ${PROBE_OVERRIDE}" >&2
    exit 3
  fi
  PROBE="${PROBE_OVERRIDE}"
  SKIP_BUILD=1
  echo "using prebuilt probe: ${PROBE}"
fi

if [[ "${SKIP_BUILD}" -eq 0 ]]; then
  if [[ ${#HCOMM_INCS[@]} -eq 0 ]]; then
    echo "ERROR: hcomm headers not found; pass --hcomm-inc (repeatable)" >&2
    exit 3
  fi
  INC_FLAGS=()
  for dir in "${HCOMM_INCS[@]}"; do INC_FLAGS+=("-I${dir}"); done
  g++ -std=c++17 -O0 -g "${SCRIPT_DIR}/hcomm_probe.cpp" \
      "${INC_FLAGS[@]}" ${HCOMM_LIB:+-L"${HCOMM_LIB}"} \
      ${SEC_LIB_DIR:+-L"${SEC_LIB_DIR}"} \
      -lhcomm -lascendcl -lc_sec -ldl -lpthread -o "${PROBE}" \
      > "${OUT}/01_build.log" 2>&1
  if [[ $? -ne 0 ]]; then
    echo "ERROR: probe build failed, see ${OUT}/01_build.log" >&2
    tail -n 30 "${OUT}/01_build.log" >&2
    exit 4
  fi
  echo "probe built: ${PROBE}"
fi

# --------------------------------------------------------------------------
# 3. static scenarios
# --------------------------------------------------------------------------
run_probe "${PROBE}" env > "${OUT}/02_env.log" 2>&1
echo "env scenario exit=$?"
run_probe "${PROBE}" eid --device "${DEV_ID}" > "${OUT}/03_eid.log" 2>&1
echo "eid scenario exit=$?"

# --------------------------------------------------------------------------
# 4. peer scenarios
# --------------------------------------------------------------------------

# A device EID is usable for D2D only on the wire named by dst_eid. Select the
# reciprocal device entries from the two hixlep configs instead of mistaking
# the first DCMI EID (which may belong to an H2D edge) for a D2D mesh port.
select_direct_eids() {
  local server_config="/etc/hixlep/ub_endpoint_npu_$1.json"
  local client_config="/etc/hixlep/ub_endpoint_npu_$2.json"
  if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 is required to select the direct NPU EIDs" >&2
    return 1
  fi
  python3 - "${server_config}" "${client_config}" <<'PY'
import json
import sys


def device_edges(path):
    try:
        with open(path, encoding="utf-8") as stream:
            document = json.load(stream)
    except (OSError, ValueError) as error:
        print(f"ERROR: cannot read direct EID config {path}: {error}",
              file=sys.stderr)
        sys.exit(1)
    entries = document.get("endpoint_list")
    if not isinstance(entries, list):
        print(f"ERROR: {path} has no endpoint_list", file=sys.stderr)
        sys.exit(1)
    return [entry for entry in entries
            if entry.get("protocol") == "ub_ctp"
            and entry.get("placement") == "device"
            and isinstance(entry.get("comm_id"), str)
            and isinstance(entry.get("dst_eid"), str)]


server_path, client_path = sys.argv[1:3]
server_edges = device_edges(server_path)
client_edges = device_edges(client_path)
for server in server_edges:
    for client in client_edges:
        if (server["dst_eid"].lower() == client["comm_id"].lower()
                and client["dst_eid"].lower() == server["comm_id"].lower()):
            print(server["comm_id"], client["comm_id"])
            sys.exit(0)
print(f"ERROR: no reciprocal device edge between {server_path} and "
      f"{client_path}; refusing to fall back to an arbitrary EID",
      file=sys.stderr)
sys.exit(1)
PY
}

run_pair() {
  local name="$1" server_placement="$2" client_placement="$3" oob_port="$4" channel="$5"
  local server_eid="${6:-}" client_eid="${7:-}" allow_first_eid="${8:-0}"
  local server_args=(server "${oob_port}" "${channel}"
                     --placement "${server_placement}" --device "${SERVER_DEV}")
  local client_args=(client "${CLIENT_HOST}" "${oob_port}" "${channel}"
                     --placement "${client_placement}" --device "${CLIENT_DEV}")
  if [[ -n "${server_eid}" ]]; then server_args+=(--eid "${server_eid}"); fi
  if [[ -n "${client_eid}" ]]; then client_args+=(--eid "${client_eid}"); fi
  if [[ "${allow_first_eid}" -eq 1 ]]; then
    server_args+=(--allow-first-eid)
    client_args+=(--allow-first-eid)
  fi

  run_probe "${PROBE}" "${server_args[@]}" > "${OUT}/10_${name}_server.log" 2>&1 &
  local server_pid=$!
  sleep 1
  run_probe "${PROBE}" "${client_args[@]}" > "${OUT}/11_${name}_client.log" 2>&1
  local client_rc=$?
  wait "${server_pid}"
  local server_rc=$?
  echo "pair ${name}: server_rc=${server_rc} client_rc=${client_rc}"
}

if [[ "${SKIP_PAIRS}" -eq 0 ]]; then
  # NPU <-> NPU: both endpoints must be the two ends of the same direct wire.
  if ! direct_eids="$(select_direct_eids "${SERVER_DEV}" "${CLIENT_DEV}")"; then
    exit 5
  fi
  read -r server_eid client_eid <<< "${direct_eids}"
  echo "npu_npu direct edge: server ${SERVER_DEV} eid=${server_eid} <-> client ${CLIENT_DEV} eid=${client_eid}"
  run_pair npu_npu device device 19501 probe-npunpu "${server_eid}" "${client_eid}"
  # NPU <-> CPU: retain the old first-EID behavior as an explicit opt-in.
  run_pair npu_cpu device host 19502 probe-npucpu "" "" 1
fi

# --------------------------------------------------------------------------
# 5. verdict
# --------------------------------------------------------------------------
verdict() {
  local item="$1" pattern="$2" file="$3" expect="$4"
  if grep -qE "${pattern}" "${file}" 2>/dev/null; then
    echo "[ITEM${item}] PASS  (${expect})"
  else
    echo "[ITEM${item}] CHECK (${expect}) — see ${file}"
  fi
}

verdict_or_skip() {
  local item="$1" pattern="$2" skip_pattern="$3" file="$4" expect="$5"
  if grep -qE "${pattern}" "${file}" 2>/dev/null; then
    echo "[ITEM${item}] PASS  (${expect})"
  elif grep -qE "${skip_pattern}" "${file}" 2>/dev/null; then
    echo "[ITEM${item}] SKIP  (${expect}) — device buffer unavailable"
  else
    echo "[ITEM${item}] CHECK (${expect}) — see ${file}"
  fi
}

echo
echo "===== first-check verdict ====="
verdict 1 'HcommWriteNbiOnThread rc=0' "${OUT}/10_npu_npu_server.log" "NBI write accepted on UB CTP"
verdict 1 'read drain rc=0' "${OUT}/11_npu_npu_client.log" "NBI read drained on UB CTP"
verdict 1 'peer write verification mismatches=0' "${OUT}/10_npu_npu_server.log" "peer write landed correctly"
verdict 1 'D2D_WRITE_S2C .*result=PASS' "${OUT}/10_npu_npu_server.log" "D2D server-to-client WRITE payload verified"
verdict 1 'D2D_WRITE_C2S .*result=PASS' "${OUT}/10_npu_npu_server.log" "D2D client-to-server WRITE payload verified"
verdict 1 'D2D_READ_S2C .*result=PASS' "${OUT}/10_npu_npu_server.log" "D2D server-to-client READ payload verified"
verdict 1 'D2D_READ_C2S .*result=PASS' "${OUT}/10_npu_npu_server.log" "D2D client-to-server READ payload verified"
verdict_or_skip 1 'H2D_WRITE .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/10_npu_cpu_server.log" "HOST to DEVICE WRITE payload verified"
verdict_or_skip 1 'D2H_WRITE .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/10_npu_cpu_server.log" "DEVICE to HOST WRITE payload verified"
verdict_or_skip 1 'H2D_READ .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/10_npu_cpu_server.log" "HOST to DEVICE READ payload verified"
verdict_or_skip 1 'D2H_READ .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/10_npu_cpu_server.log" "DEVICE to HOST READ payload verified"
verdict 2 '=> memory registered after READY' "${OUT}/11_npu_npu_client.log" "late registration visibility decided"
verdict 3 'final_status=0' "${OUT}/10_npu_npu_server.log" "handshake reached READY"
verdict 4 'HcommEndpointGetListenPort rc=0' "${OUT}/10_npu_npu_server.log" "listen port reported"
verdict 4 'HcommChannelGetRemoteMems rc=0' "${OUT}/10_npu_npu_server.log" "exchangeAllMems exposure listed"
verdict 5 'dev eid=' "${OUT}/03_eid.log" "device EIDs decoded"
verdict 5 'host dev=' "${OUT}/03_eid.log" "host EIDs parsed from urma_admin"
verdict 6 'device EIDs discovered=[1-9]' "${OUT}/03_eid.log" "dcmiv2 EID enumeration works"
verdict 6 'dsmi_get_device_info\(62,3\) rc=0' "${OUT}/03_eid.log" "DSMI UB device name works"
verdict 7 'HcommThreadAbort' "${OUT}/10_npu_npu_server.log" "abort semantics observed (rc, or not exported by this build)"

echo
echo "full logs: ${OUT}"
echo "NOTE: ITEM2/ITEM5/ITEM6 need a human reading the logs; ITEM1 failing means"
echo "      the data path must not use NBI on UB CTP (blocking for the backend)."

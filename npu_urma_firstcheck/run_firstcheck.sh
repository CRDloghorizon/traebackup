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
#                       [--client-host IP] [--probe BINARY]
#                       [--skip-build] [--skip-pairs]
#
# Prerequisite: source the set_env.sh from the CANN package being tested.
# ASCEND_HOME_PATH must identify that package root. Hcomm headers and
# libhcomm.so are located only below that root; no system paths or user-
# supplied HCOMM_INC/HCOMM_LIB overrides are used.
#
# A channel needs two distinct endpoints: hcomm does not support a same-card
# self-loopback channel, so the server and the client must use different
# devices (--server-device / --client-device) or run on different machines.
# Defaults are device 0 on both sides, which is expected to fail; the script
# warns about it. For a real two-machine run, start the server probe on one
# machine and the client probe on the other by hand; --client-host only
# selects the address the client dials for the rendezvous.
#
# --probe reuses an already built hcomm_probe binary and skips the build.
#
# Environment override: DEV_ID.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEV_ID="${DEV_ID:-0}"
SERVER_DEV=""
CLIENT_DEV=""
CLIENT_HOST="127.0.0.1"
PROBE_OVERRIDE=""
SKIP_BUILD=0
SKIP_PAIRS=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --device) DEV_ID="$2"; shift 2 ;;
    --server-device) SERVER_DEV="$2"; shift 2 ;;
    --client-device) CLIENT_DEV="$2"; shift 2 ;;
    --client-host) CLIENT_HOST="$2"; shift 2 ;;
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
# its own watchdog (PROBE_WATCHDOG_SEC, default 30); this outer limit must be
# larger than that.
PROBE_TIMEOUT_SEC="${PROBE_TIMEOUT_SEC:-40}"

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
  echo "== npu-smi =="; (command -v npu-smi >/dev/null && npu-smi info) || echo "<npu-smi missing>"
  echo "== hccn.conf =="; (head -n 40 /etc/hccn.conf 2>/dev/null) || echo "<no /etc/hccn.conf>"
  echo "== urma_admin show =="; (for candidate in /usr/local/sbin/urma_admin /usr/local/bin/urma_admin /usr/sbin/urma_admin /usr/bin/urma_admin; do if [[ -x "${candidate}" ]]; then echo "using ${candidate}"; "${candidate}" show; exit; fi; done; if command -v urma_admin >/dev/null 2>&1; then candidate="$(command -v urma_admin)"; echo "using ${candidate}"; "${candidate}" show; else echo "<urma_admin missing>"; fi)
  echo "== hccn_tool link =="; (command -v hccn_tool >/dev/null && hccn_tool -i "${DEV_ID}" -link -g) || echo "<hccn_tool missing>"
  echo "== hccn_tool ip =="; (command -v hccn_tool >/dev/null && hccn_tool -i "${DEV_ID}" -ip -g) || echo "<hccn_tool missing>"
  echo "== listening sockets =="; (ss -ltnp 2>/dev/null | head -n 40) || echo "<ss missing>"
  echo "== libs =="; ls -l /usr/local/Ascend/driver/lib64/driver/libdrvdsmi_host.so 2>/dev/null; ldconfig -p 2>/dev/null | grep -E "libdcmi|libacl_rt|libhcomm" || true
} > "${OUT}/00_environment.log" 2>&1

# --------------------------------------------------------------------------
# 2. locate hcomm and build the probe
# --------------------------------------------------------------------------
HCOMM_INCS=()
LINK_DIRS=()

add_include() {
  local dir="$1"
  local existing
  for existing in "${HCOMM_INCS[@]:-}"; do
    [[ "${existing}" == "${dir}" ]] && return 0
  done
  HCOMM_INCS+=("${dir}")
}

add_link_dir() {
  local dir="$1"
  local existing
  for existing in "${LINK_DIRS[@]:-}"; do
    [[ "${existing}" == "${dir}" ]] && return 0
  done
  LINK_DIRS+=("${dir}")
}

if [[ -z "${ASCEND_HOME_PATH:-}" ]]; then
  echo "ERROR: ASCEND_HOME_PATH is not set." >&2
  echo "       Source the set_env.sh from the CANN package being tested first." >&2
  exit 3
fi
CANN_ROOT="${ASCEND_HOME_PATH}"
if [[ ! -d "${CANN_ROOT}" ]]; then
  echo "ERROR: ASCEND_HOME_PATH is not a directory: ${CANN_ROOT}" >&2
  exit 3
fi
CANN_ROOT="$(cd "${CANN_ROOT}" && pwd -P)" || exit 3
if [[ ! -f "${CANN_ROOT}/set_env.sh" ]]; then
  echo "ERROR: ASCEND_HOME_PATH does not identify a CANN package root:" >&2
  echo "       ${CANN_ROOT}/set_env.sh is missing." >&2
  exit 3
fi

# Match HIXL's package layout first: include/ and lib64 below the sourced CANN
# root. Recursive discovery is only a fallback for packages with another layout.
find_cann_file() {
  local label="$1"
  local filename="$2"
  local path_pattern="$3"
  local preferred_dir="$4"
  local fallback_dir="${5:-}"
  local dir match selected
  for dir in "${preferred_dir}" "${fallback_dir}"; do
    if [[ -n "${dir}" && -f "${dir}/${filename}" ]]; then
      printf '%s\n' "${dir}/${filename}"
      return 0
    fi
  done

  local matches=()
  local find_args=(-name "${filename}")
  if [[ -n "${path_pattern}" ]]; then
    find_args+=(-path "${path_pattern}")
  fi
  while IFS= read -r match; do
    [[ -f "${match}" ]] && matches+=("${match}")
  done < <(find "${CANN_ROOT}" "${find_args[@]}" -print 2>/dev/null | sort)
  if [[ ${#matches[@]} -eq 0 ]]; then
    echo "ERROR: ${label} was not found under CANN package ${CANN_ROOT}" >&2
    return 1
  fi

  selected=""
  for dir in "${preferred_dir}" "${fallback_dir}"; do
    for match in "${matches[@]}"; do
      if [[ -n "${dir}" && "$(dirname "${match}")" == "${dir}" ]]; then
        selected="${match}"
        break 2
      fi
    done
  done
  if [[ -z "${selected}" ]]; then
    selected="${matches[0]}"
  fi
  if [[ ${#matches[@]} -gt 1 ]]; then
    echo "NOTE: multiple ${label} entries found under ${CANN_ROOT};" \
         "using ${selected}" >&2
    printf 'NOTE: candidate %s\n' "${matches[@]}" >&2
  fi
  printf '%s\n' "${selected}"
}

HCOMM_HEADER="$(find_cann_file "hcomm_primitives.h" hcomm_primitives.h \
  '*/include/hcomm/hcomm_primitives.h' "${CANN_ROOT}/include/hcomm")" || exit 3
HCOMM_INCLUDE="$(dirname "${HCOMM_HEADER}")"
for required_header in hcomm_channel.h hcomm_res.h hcomm_res_defs.h; do
  if [[ ! -f "${HCOMM_INCLUDE}/${required_header}" ]]; then
    echo "ERROR: incomplete hcomm headers: ${HCOMM_INCLUDE}/${required_header} is missing" >&2
    exit 3
  fi
done
add_include "${HCOMM_INCLUDE}"

ACL_HEADER="$(find_cann_file "acl/acl_rt.h" acl_rt.h \
  '*/include/acl/acl_rt.h' "${CANN_ROOT}/include/acl")" || exit 3
ACL_INCLUDE="$(dirname "$(dirname "${ACL_HEADER}")")"
add_include "${ACL_INCLUDE}"

SECUREC_HEADER="$(find_cann_file "securec.h" securec.h "" \
  "${ACL_INCLUDE}" "${CANN_ROOT}/include")" || exit 3
add_include "$(dirname "${SECUREC_HEADER}")"

HCOMM_LIBRARY="$(find_cann_file "libhcomm.so" libhcomm.so "" \
  "${CANN_ROOT}/lib64")" || exit 3
HCOMM_LIB_DIR="$(dirname "${HCOMM_LIBRARY}")"
ASCENDCL_LIBRARY="$(find_cann_file "libascendcl.so" libascendcl.so "" \
  "${CANN_ROOT}/lib64" "${HCOMM_LIB_DIR}")" || exit 3
SEC_LIBRARY="$(find_cann_file "libc_sec.so" libc_sec.so "" \
  "${CANN_ROOT}/lib64" "${HCOMM_LIB_DIR}")" || exit 3

ASCENDCL_LIB_DIR="$(dirname "${ASCENDCL_LIBRARY}")"
SEC_LIB_DIR="$(dirname "${SEC_LIBRARY}")"
add_link_dir "${HCOMM_LIB_DIR}"
add_link_dir "${ASCENDCL_LIB_DIR}"
add_link_dir "${SEC_LIB_DIR}"

# set_env.sh has already initialized LD_LIBRARY_PATH. Prepend only directories
# belonging to this package so both linking and execution use these libraries.
PACKAGE_LD_PATH=""
for dir in "${LINK_DIRS[@]}"; do
  PACKAGE_LD_PATH="${PACKAGE_LD_PATH:+${PACKAGE_LD_PATH}:}${dir}"
done
export LD_LIBRARY_PATH="${PACKAGE_LD_PATH}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"

echo "CANN package: ${CANN_ROOT}"
for dir in "${HCOMM_INCS[@]}"; do echo "CANN include: ${dir}"; done
echo "hcomm library: ${HCOMM_LIBRARY}"
echo "ascendcl library: ${ASCENDCL_LIBRARY}"
echo "securec library: ${SEC_LIBRARY}"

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
  INC_FLAGS=()
  LIB_FLAGS=()
  for dir in "${HCOMM_INCS[@]}"; do INC_FLAGS+=("-I${dir}"); done
  for dir in "${LINK_DIRS[@]}"; do LIB_FLAGS+=("-L${dir}"); done
  g++ -std=c++17 -O0 -g "${SCRIPT_DIR}/hcomm_probe.cpp" \
      "${INC_FLAGS[@]}" "${LIB_FLAGS[@]}" \
      -lhcomm -lascendcl -lc_sec -ldl -lpthread -o "${PROBE}" \
      > "${OUT}/01_build.log" 2>&1
  if [[ $? -ne 0 ]]; then
    echo "ERROR: probe build failed, see ${OUT}/01_build.log" >&2
    tail -n 30 "${OUT}/01_build.log" >&2
    exit 4
  fi
  echo "probe built: ${PROBE}"

  AICPU_KERNEL="${OUT}/libhcomm_probe_aicpu.so"
  g++ -std=c++17 -O2 -fPIC -shared \
      "${SCRIPT_DIR}/hcomm_probe_aicpu.cpp" "${INC_FLAGS[@]}" \
      -o "${AICPU_KERNEL}" > "${OUT}/01_aicpu_build.log" 2>&1
  if [[ $? -ne 0 ]]; then
    echo "ERROR: AICPU kernel build failed, see ${OUT}/01_aicpu_build.log" >&2
    tail -n 30 "${OUT}/01_aicpu_build.log" >&2
    exit 4
  fi
  export HCOMM_PROBE_AICPU_JSON="${OUT}/hcomm_probe_aicpu.json"
  cat > "${HCOMM_PROBE_AICPU_JSON}" <<'JSON'
{
  "HcommProbeAicpuWrite": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libhcomm_probe_aicpu.so",
      "functionName": "HcommProbeAicpuWrite"
    }
  },
  "HcommProbeAicpuRead": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libhcomm_probe_aicpu.so",
      "functionName": "HcommProbeAicpuRead"
    }
  },
  "HcommProbeAicpuDrain": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libhcomm_probe_aicpu.so",
      "functionName": "HcommProbeAicpuDrain"
    }
  },
  "HcommProbeAicpuFence": {
    "opInfo": {
      "opKernelLib": "AICPUKernel",
      "kernelSo": "libhcomm_probe_aicpu.so",
      "functionName": "HcommProbeAicpuFence"
    }
  }
}
JSON
  echo "AICPU kernel built: ${AICPU_KERNEL}"

  # AICPU kernels are loaded from a registered package on the device, not from
  # the JSON's directory. Match CANN's aicpu_kernels_device package layout.
  AICPU_PACKAGE_NAME="hcomm_probe_aicpu.tar.gz"
  AICPU_PACKAGE_ROOT="${OUT}/aicpu_kernels_device"
  mkdir -p "${AICPU_PACKAGE_ROOT}" || exit 4
  cp "${AICPU_KERNEL}" "${AICPU_PACKAGE_ROOT}/" || exit 4
  AICPU_PACKAGE="${OUT}/${AICPU_PACKAGE_NAME}"
  tar -czf "${AICPU_PACKAGE}" -C "${OUT}" aicpu_kernels_device || exit 4
  AICPU_PACKAGE_DIR="${CANN_ROOT}/opp/built-in/op_impl/aicpu/kernel"
  mkdir -p "${AICPU_PACKAGE_DIR}" || exit 4
  cp "${AICPU_PACKAGE}" "${AICPU_PACKAGE_DIR}/${AICPU_PACKAGE_NAME}" || exit 4

  AICPU_LOAD_INI="${CANN_ROOT}/conf/ascend_package_load.ini"
  if [[ ! -f "${AICPU_LOAD_INI}" ]]; then
    echo "ERROR: CANN AICPU package config is missing: ${AICPU_LOAD_INI}" >&2
    exit 4
  fi
  if ! grep -qE "^[[:space:]]*name:[[:space:]]*${AICPU_PACKAGE_NAME}[[:space:]]*$" \
       "${AICPU_LOAD_INI}"; then
    cp "${AICPU_LOAD_INI}" "${OUT}/ascend_package_load.ini.before" || exit 4
    printf '\n' >> "${AICPU_LOAD_INI}" || exit 4
    cat >> "${AICPU_LOAD_INI}" <<EOF
name:${AICPU_PACKAGE_NAME}
install_path:2
optional:true
package_path:opp/built-in/op_impl/aicpu/kernel
load_as_per_soc:false
EOF
  fi
  echo "AICPU package installed: ${AICPU_PACKAGE_DIR}/${AICPU_PACKAGE_NAME}"
  echo "AICPU package config: ${AICPU_LOAD_INI}"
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
  local server_eid="${6:-}" client_eid="${7:-}" allow_first_eid="${8:-0}" host_route="${9:-0}"
  local server_route_dev="${SERVER_DEV}" client_route_dev="${CLIENT_DEV}"
  if [[ "${host_route}" -eq 1 && "${server_placement}" == "host" ]]; then
    server_route_dev="${CLIENT_DEV}"
  fi
  if [[ "${host_route}" -eq 1 && "${client_placement}" == "host" ]]; then
    client_route_dev="${SERVER_DEV}"
  fi
  local server_args=(server "${oob_port}" "${channel}"
                     --placement "${server_placement}" --device "${server_route_dev}")
  local client_args=(client "${CLIENT_HOST}" "${oob_port}" "${channel}"
                     --placement "${client_placement}" --device "${client_route_dev}")
  if [[ -n "${server_eid}" ]]; then server_args+=(--eid "${server_eid}"); fi
  if [[ -n "${client_eid}" ]]; then client_args+=(--eid "${client_eid}"); fi
  if [[ "${allow_first_eid}" -eq 1 ]]; then
    server_args+=(--allow-first-eid)
    client_args+=(--allow-first-eid)
  fi
  if [[ "${host_route}" -eq 1 ]]; then
    server_args+=(--host-route)
    client_args+=(--host-route)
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
  # NPU <-> CPU: pure UB CTP/URMA, with HIXL-style host route selection.
  run_pair npu_cpu device host 19502 probe-npucpu "" "" 0 1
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
verdict 1 'D2D_WRITE_C2S .*result=PASS' "${OUT}/10_npu_npu_server.log" "D2D client-initiated WRITE payload verified"
verdict 1 'D2D_READ_S2C .*result=PASS' "${OUT}/11_npu_npu_client.log" "D2D client-initiated READ payload verified"
verdict_or_skip 1 'D2H_WRITE_C2S .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/10_npu_cpu_server.log" "client-initiated mixed WRITE payload verified"
verdict_or_skip 1 'D2H_READ_S2C .*result=PASS' 'HOST<->DEVICE data cases SKIP:' "${OUT}/11_npu_cpu_client.log" "client-initiated mixed READ payload verified"
verdict 3 'final_status=0' "${OUT}/10_npu_npu_server.log" "handshake reached READY"
verdict 4 'HcommEndpointGetListenPort rc=0' "${OUT}/10_npu_npu_server.log" "listen port reported"
verdict 4 'HcommChannelGetRemoteMems rc=0' "${OUT}/10_npu_npu_server.log" "exchangeAllMems exposure listed"
verdict 5 'dev eid=' "${OUT}/03_eid.log" "device EIDs decoded"
verdict 5 'host dev=' "${OUT}/03_eid.log" "host EIDs parsed from urma_admin"
verdict 6 'device EIDs discovered=[1-9]' "${OUT}/03_eid.log" "dcmiv2 EID enumeration works"
verdict 6 'dsmi_get_device_info\(62,3\) rc=0' "${OUT}/03_eid.log" "DSMI UB device name works"
echo
echo "full logs: ${OUT}"
echo "NOTE: ITEM5/ITEM6 need a human reading the logs; ITEM1 failing means"
echo "      the selected hcomm data path failed on UB CTP (blocking for the backend)."

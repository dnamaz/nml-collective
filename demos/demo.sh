#!/bin/bash
# NML Collective — Full Stack Demo
#
# Brings up the complete 8-role collective, runs the full pipeline,
# and shows live output from each layer.
#
# Three-tier LLM pipeline (oracle + architect):
#   Stage 1 — External cloud model (OpenRouter, e.g. Haiku) provides deep context
#   Stage 2 — Local NML think model (nml-think-v2-4bit) for NML-specific reasoning
#   Stage 3 — Local NML code model (nml-v09-merged-6bit) for exact code generation
#
# Before running with local models, start the mlx_lm servers:
#   cd nml-model-training
#   python -m mlx_lm.server --model models/nml-think-v2-4bit \
#       --adapter mlx_training_think/adapters --port 8084 &
#   python -m mlx_lm.server --model models/nml-v09-merged-6bit --port 8085 &
#
# Usage:
#   bash demos/demo.sh                          (templates only, no LLM)
#   bash demos/demo.sh --llm-api-key=sk-or-v1-...
#       (OpenRouter Haiku as external stage, no local models)
#   bash demos/demo.sh --llm-api-key=sk-or-v1-... \
#                      --think-host=localhost --think-port=8084 \
#                      --think-model=nml-think-v2-4bit \
#                      --code-host=localhost  --code-port=8085 \
#                      --code-model=nml-v09-merged-6bit
#       (full three-tier: OpenRouter + local think + local code)
#   bash demos/demo.sh --llm-api-key=sk-or-v1-... --llm-model=openai/gpt-4o
#       (override OpenRouter model)
#   bash demos/demo.sh --llm-host=127.0.0.1 --llm-port=8080 \
#                      --llm-path=/v1/chat/completions   (fully local LLM, no key)
#   BROKER_HOST=192.168.1.10 bash demos/demo.sh   (remote broker)
#   bash demos/demo.sh --llm-api-key=sk-or-v1-... \
#                      --personality-file=demos/personality.txt
#       (Apply a system prompt to the emissary's think stage — shapes the
#        tone of the reasoning text users see in the dashboard.)

set -e
cd "$(dirname "$0")/.."

# Git Bash / MSYS2 auto-translates Unix-style "/foo" args into Windows paths
# (e.g. --llm-path=/v1/chat/completions becomes C:/Program Files/Git/v1/...
# when handed to a native Windows binary). Disable that here so HTTP path
# arguments survive intact. POSIX shells ignore this var.
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL='*'

# Pick a working Python for the per-phase JSON formatters. On Windows the
# `python3` shim from Microsoft Store is the first thing in PATH but exits
# non-zero with "Python was not found"; that crashes Phase 8's pipeline
# under `set -e`. Prefer `python3` only if it's actually executable, else
# fall back to `python`.
PYTHON=""
for _candidate in python3 python python.exe; do
    if command -v "$_candidate" >/dev/null 2>&1 \
        && "$_candidate" --version >/dev/null 2>&1; then
        PYTHON="$_candidate"
        break
    fi
done
if [[ -z "$PYTHON" ]]; then
    echo "WARN: no working python found — phase summaries will be skipped" >&2
fi

# shellcheck source=demos/_lib.sh
source demos/_lib.sh
trap nml_cleanup EXIT INT TERM

LLM_HOST="openrouter.ai"
LLM_PORT="443"
LLM_PATH="/api/v1/chat/completions"
LLM_API_KEY=""
LLM_MODEL="anthropic/claude-haiku-4.5"  # external stage (OpenRouter). Note:
                                        # OpenRouter expects the short public ID
                                        # (e.g. claude-haiku-4.5, no -20251001
                                        # date suffix). If 400s, fall back to
                                        # anthropic/claude-3.5-haiku.
THINK_HOST=""                                      # local nml-think-v2-4bit
THINK_PORT="8084"
CODE_HOST=""                                       # local nml-v09-merged-6bit
CODE_PORT="8085"
LOG_FILE=""
PERSONALITY=""                                     # inline emissary personality text
PERSONALITY_FILE=""                                # or path to a file holding it
DEBUG_TOOLS=0                                      # emissary --debug-tools flag
EMISSARY_PATH=""                                   # override --llm-path for emissary only
                                                   # (three-tier: local llama.cpp uses
                                                   # /v1/chat/completions, not OpenRouter's
                                                   # /api/v1/chat/completions)

# mlx_lm.server exposes models by their full absolute path — compute at runtime
_NML_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
THINK_MODEL="${_NML_ROOT}/nml-model-training/models/nml-think-v2-4bit"
CODE_MODEL="${_NML_ROOT}/nml-model-training/models/nml-v09-merged-6bit"
_args=("$@")
_i=0
while (( _i < ${#_args[@]} )); do
    _arg="${_args[$_i]}"
    case "$_arg" in
        --llm-host=*)      LLM_HOST="${_arg#*=}" ;;
        --llm-host)        _i=$(( _i+1 )); LLM_HOST="${_args[$_i]}" ;;
        --llm-port=*)      LLM_PORT="${_arg#*=}" ;;
        --llm-port)        _i=$(( _i+1 )); LLM_PORT="${_args[$_i]}" ;;
        --llm-path=*)      LLM_PATH="${_arg#*=}" ;;
        --llm-path)        _i=$(( _i+1 )); LLM_PATH="${_args[$_i]}" ;;
        --llm-api-key=*)   LLM_API_KEY="${_arg#*=}" ;;
        --llm-api-key)     _i=$(( _i+1 )); LLM_API_KEY="${_args[$_i]}" ;;
        --llm-model=*)     LLM_MODEL="${_arg#*=}" ;;
        --llm-model)       _i=$(( _i+1 )); LLM_MODEL="${_args[$_i]}" ;;
        --think-host=*)    THINK_HOST="${_arg#*=}" ;;
        --think-host)      _i=$(( _i+1 )); THINK_HOST="${_args[$_i]}" ;;
        --think-port=*)    THINK_PORT="${_arg#*=}" ;;
        --think-port)      _i=$(( _i+1 )); THINK_PORT="${_args[$_i]}" ;;
        --think-model=*)   THINK_MODEL="${_arg#*=}" ;;
        --think-model)     _i=$(( _i+1 )); THINK_MODEL="${_args[$_i]}" ;;
        --code-host=*)     CODE_HOST="${_arg#*=}" ;;
        --code-host)       _i=$(( _i+1 )); CODE_HOST="${_args[$_i]}" ;;
        --code-port=*)     CODE_PORT="${_arg#*=}" ;;
        --code-port)       _i=$(( _i+1 )); CODE_PORT="${_args[$_i]}" ;;
        --code-model=*)    CODE_MODEL="${_arg#*=}" ;;
        --code-model)      _i=$(( _i+1 )); CODE_MODEL="${_args[$_i]}" ;;
        --log-file=*)      LOG_FILE="${_arg#*=}" ;;
        --log-file)        _i=$(( _i+1 )); LOG_FILE="${_args[$_i]}" ;;
        --personality=*)       PERSONALITY="${_arg#*=}" ;;
        --personality)         _i=$(( _i+1 )); PERSONALITY="${_args[$_i]}" ;;
        --personality-file=*)  PERSONALITY_FILE="${_arg#*=}" ;;
        --personality-file)    _i=$(( _i+1 )); PERSONALITY_FILE="${_args[$_i]}" ;;
        --emissary-path=*)     EMISSARY_PATH="${_arg#*=}" ;;
        --emissary-path)       _i=$(( _i+1 )); EMISSARY_PATH="${_args[$_i]}" ;;
        --debug-tools)         DEBUG_TOOLS=1 ;;
    esac
    _i=$(( _i+1 ))
done
unset _args _i _arg

# Build reusable flag arrays for agent start calls
_llm_args=()
[[ -n "$LLM_HOST"    ]] && _llm_args+=(--llm-host "$LLM_HOST")
[[ -n "$LLM_PORT"    ]] && _llm_args+=(--llm-port "$LLM_PORT")
[[ -n "$LLM_PATH"    ]] && _llm_args+=(--llm-path "$LLM_PATH")
[[ -n "$LLM_API_KEY" ]] && _llm_args+=(--llm-api-key "$LLM_API_KEY")
[[ -n "$LLM_MODEL"   ]] && _llm_args+=(--llm-model "$LLM_MODEL")
[[ -n "$THINK_HOST"  ]] && _llm_args+=(--think-host "$THINK_HOST")
[[ -n "$THINK_PORT"  ]] && _llm_args+=(--think-port "$THINK_PORT")
[[ -n "$THINK_MODEL" ]] && _llm_args+=(--think-model "$THINK_MODEL")
[[ -n "$CODE_HOST"   ]] && _llm_args+=(--code-host "$CODE_HOST")
[[ -n "$CODE_PORT"   ]] && _llm_args+=(--code-port "$CODE_PORT")
[[ -n "$CODE_MODEL"  ]] && _llm_args+=(--code-model "$CODE_MODEL")

_infer_args=()
[[ -n "$LLM_API_KEY" ]] && _infer_args+=(--llm-api-key "$LLM_API_KEY")
# Emissary uses one --llm-path for both think and code stages; if EMISSARY_PATH
# is set (typically for 3-tier with local llama.cpp on /v1/chat/completions)
# it overrides LLM_PATH here — oracle/architect keep using LLM_PATH separately.
if [[ -n "$EMISSARY_PATH" ]]; then
    _infer_args+=(--llm-path "$EMISSARY_PATH")
elif [[ -n "$LLM_PATH" ]]; then
    _infer_args+=(--llm-path "$LLM_PATH")
fi

# Emissary /infer: resolve think and code stages as pairs. Each stage can
# point at either an explicitly-configured local model OR fall back to the
# external LLM (LLM_HOST) — both host *and* model must stay consistent, or
# we'd POST an OpenRouter-style model name to a local server (or vice versa).
if [[ -n "$THINK_HOST" ]]; then
    _infer_args+=(--think-host "$THINK_HOST")
    [[ -n "$THINK_PORT"  ]] && _infer_args+=(--think-port "$THINK_PORT")
    [[ -n "$THINK_MODEL" ]] && _infer_args+=(--think-model "$THINK_MODEL")
elif [[ -n "$LLM_HOST" ]]; then
    _infer_args+=(--think-host "$LLM_HOST" --think-port "${LLM_PORT:-443}")
    [[ -n "$LLM_MODEL" ]] && _infer_args+=(--think-model "$LLM_MODEL")
fi

if [[ -n "$CODE_HOST" ]]; then
    _infer_args+=(--code-host "$CODE_HOST")
    [[ -n "$CODE_PORT"  ]] && _infer_args+=(--code-port "$CODE_PORT")
    [[ -n "$CODE_MODEL" ]] && _infer_args+=(--code-model "$CODE_MODEL")
elif [[ -n "$LLM_HOST" ]]; then
    _infer_args+=(--code-host "$LLM_HOST" --code-port "${LLM_PORT:-443}")
    [[ -n "$LLM_MODEL" ]] && _infer_args+=(--code-model "$LLM_MODEL")
fi
# Operator-configurable emissary personality (shapes reasoning tone). File
# takes precedence over inline when both are given — same precedence the
# emissary applies internally if both flags reach it. */
if [[ -n "$PERSONALITY_FILE" ]]; then
    if [[ -f "$PERSONALITY_FILE" ]]; then
        _infer_args+=(--personality-file "$PERSONALITY_FILE")
    else
        echo "WARN: --personality-file not found: $PERSONALITY_FILE" >&2
    fi
elif [[ -n "$PERSONALITY" ]]; then
    _infer_args+=(--personality "$PERSONALITY")
fi
[[ "$DEBUG_TOOLS" == "1" ]] && _infer_args+=(--debug-tools)

# Route the emissary's classifier + chat fallback + rewrite through the
# external LLM (LLM_HOST / LLM_PATH / LLM_MODEL — typically OpenRouter
# Haiku) — local NML-specialized models like nml-think-v2 misclassify
# tools and produce gibberish on small-talk. Falls back automatically if
# LLM_HOST isn't set, so non-three-tier setups are unchanged.
if [[ -n "$LLM_HOST" ]]; then
    _infer_args+=(--router-host "$LLM_HOST")
    [[ -n "$LLM_PORT"  ]] && _infer_args+=(--router-port  "$LLM_PORT")
    [[ -n "$LLM_PATH"  ]] && _infer_args+=(--router-path  "$LLM_PATH")
    [[ -n "$LLM_MODEL" ]] && _infer_args+=(--router-model "$LLM_MODEL")
fi

echo "═══════════════════════════════════════════════════════"
echo "  NML Collective — Full Stack Demo"
echo "═══════════════════════════════════════════════════════"
echo "  External: ${LLM_HOST}:${LLM_PORT}  model=${LLM_MODEL}"
[[ -n "$THINK_HOST"  ]] && echo "  Think:    ${THINK_HOST}:${THINK_PORT}  model=${THINK_MODEL}"
[[ -n "$CODE_HOST"   ]] && echo "  Code:     ${CODE_HOST}:${CODE_PORT}   model=${CODE_MODEL}"
[[ -n "$LLM_API_KEY" ]] && echo "  Auth:     OpenRouter key set"
[[ -n "$LOG_FILE"    ]] && echo "  Log:      $LOG_FILE"
if [[ -n "$PERSONALITY_FILE" ]]; then
    echo "  Emissary personality: $PERSONALITY_FILE"
elif [[ -n "$PERSONALITY" ]]; then
    echo "  Emissary personality: (inline, ${#PERSONALITY} chars)"
fi
echo ""

nml_check_build

# ── Phase 1: Infrastructure ───────────────────────────────
echo "━━━ Phase 1: Starting infrastructure ━━━"
# --no-auth disables Mosquitto username/password authentication.
# This is intentional for local development — all traffic stays on 127.0.0.1
# (loopback) and is unencrypted (plain MQTT on port 1883, no TLS).
# For production: remove --no-auth and issue credentials via
#   POST /credentials/issue  (Herald REST API on port 9000)
# then configure TLS (port 8883) in the Herald mosquitto.conf.
nml_start_herald --no-auth

# Wait for Mosquitto to be fully ready (up to 20 seconds)
echo -n "  Waiting for broker..."
for _i in $(seq 1 40); do
    # mosquitto_sub --help test would work, but simplest: just wait
    # for the port AND give Mosquitto time to finish its init
    if (: < /dev/tcp/"$BROKER_HOST"/"$BROKER_PORT") 2>/dev/null; then
        sleep 3   # Mosquitto opens port before it's fully ready for MQTT
        echo " ready"
        break
    fi
    sleep 0.5
done

nml_start sentient  prime    9001
sleep 1
nml_start custodian vault    9010
sleep 2

# ── Phase 2: Compute layer ────────────────────────────────
echo ""
echo "━━━ Phase 2: Starting workers and enforcer ━━━"
nml_start worker    worker_1 9002 --data demos/agent1.nml.data
nml_start worker    worker_2 9003 --data demos/agent2.nml.data
nml_start worker    worker_3 9004 --data demos/agent3.nml.data
sleep 1

# Enforcer has no HTTP port — start it directly
echo "[guardian] Starting enforcer (MQTT daemon)"
"roles/enforcer/enforcer_agent${_EXT}" \
    --name guardian \
    --broker "$BROKER_HOST" --broker-port "$BROKER_PORT" &
PIDS+=($!)
sleep 2

# ── Phase 3: Intelligence + external boundary ─────────────
echo ""
echo "━━━ Phase 3: Starting oracle, architect, emissary ━━━"
nml_start oracle    sibyl    9020 "${_llm_args[@]}" ${LOG_FILE:+--log-file "$LOG_FILE"}
nml_start architect daedalus 9005 "${_llm_args[@]}"
nml_start emissary  gateway  8080 --api-key "demo-key" "${_infer_args[@]}"
sleep 3

# ── Mesh status ───────────────────────────────────────────
nml_check_mesh 9001 9010 9020 9005 8080

# Phases 4-8 are demonstrative tests (ingest sample data, generate a program,
# show the consensus pipeline, dump pool stats). They aren't required for
# the running mesh — workers/oracle/emissary are already up. Relax set -e
# so one phase's failure (architect template miss, python pipe error, etc.)
# doesn't tear down a working collective. We re-enable set -e before the
# main `wait` so the EXIT trap still does cleanup on Ctrl+C.
set +e

# ── Phase 4: Data ingestion (Custodian) ───────────────────
echo ""
echo "━━━ Phase 4: Ingest transaction data via Custodian ━━━"
REGIONS=("us" "eu" "asia")
declare -a HASHES
for i in 0 1 2; do
    region="${REGIONS[$i]}"
    resp=$(curl -s -X POST http://localhost:9010/ingest \
        -H "Content-Type: application/json" \
        -d "{
              \"name\":   \"transactions_${region}\",
              \"author\": \"worker_$((i+1))\",
              \"data\":   [0.12,0.85,0.03,0.15,0.0,0.10,
                          0.25,0.50,0.08,0.25,0.0,0.15,
                          0.08,0.95,0.01,0.10,0.0,0.05,
                          0.30,0.40,0.12,0.35,0.0,0.20,
                          0.18,0.60,0.05,0.20,1.0,0.15],
              \"shape\":  [5, 6]
            }" 2>/dev/null)
    hash=$(echo "$resp" | grep -o '"hash":"[^"]*"' | cut -d'"' -f4)
    HASHES+=("$hash")
    echo "  transactions_${region}  hash=${hash:-?}"
done

echo ""
echo "  Approving all items..."
for hash in "${HASHES[@]}"; do
    [[ -z "$hash" ]] && continue
    curl -s -X POST http://localhost:9010/approve \
        -H "Content-Type: application/json" \
        -d "{\"hash\":\"$hash\",\"reason\":\"schema valid\"}" > /dev/null
    echo "  Approved: $hash"
done

# ── Phase 5: Architect generates a program ────────────────
# Architect uses template engine (primary) or LLM (fallback).
# On success it publishes MSG_PROGRAM via MQTT → Sentient signs → workers execute.
echo ""
echo "━━━ Phase 5: Architect generates and broadcasts program ━━━"
BUILD=$(curl -s --max-time 60 -X POST http://localhost:9005/generate \
    -H "Content-Type: application/json" \
    -d '{"spec": "fraud detection on credit card transactions"}' 2>/dev/null)
echo "$BUILD" | ${PYTHON:-python} -c "
import sys, json
d = json.load(sys.stdin)
if not d.get('ok'):
    print(f'  ERROR: {d.get(\"error\", \"unknown\")}')
    sys.exit(1)
prov = d.get('provenance', '?')
tid  = d.get('template_id', -1)
prov_str = f'template #{tid}' if tid >= 0 else 'llm'
print(f'  Provenance: {prov_str}')
print(f'  Hash:       {d.get(\"hash\",\"?\")}')
print(f'  Validated:  {d.get(\"validated\",\"?\")}')
print(f'  Spec:       {d.get(\"spec\",\"?\")[:60]}')
print(f'  Broadcast:  MSG_PROGRAM → MQTT → Sentient → Workers')
" 2>/dev/null || echo "  (generation failed or timed out — check architect log)"

# ── Phase 6: Confirm distribution ────────────────────────────────────────────
# Programs reach workers via MQTT (Architect → Sentient → Workers).
# There is no HTTP /program endpoint on Sentient — the MQTT path is the only path.
echo ""
echo "━━━ Phase 6: Waiting for workers to execute ━━━"
echo "  Program broadcast via MQTT (Architect → Sentient → Workers)"

echo "  Waiting for workers to execute..."
sleep 7

# ── Phase 7: Oracle assessment ────────────────────────────
echo ""
echo "━━━ Phase 7: Oracle consensus assessment ━━━"
curl -s http://localhost:9020/assessments 2>/dev/null \
    | ${PYTHON:-python} -c "
import sys, json
data = json.load(sys.stdin)
entries = data if isinstance(data, list) else data.get('assessments', [])
if not entries:
    print('  (results still propagating)')
for a in entries:
    print(f'  program={a.get(\"phash\",\"?\")[:16]}')
    print(f'    raw mean    = {a.get(\"raw_mean\", 0):.6f}')
    print(f'    weighted    = {a.get(\"weighted_mean\", 0):.6f}')
    print(f'    confidence  = {a.get(\"confidence\", 0):.4f}')
    print(f'    voters      = {a.get(\"vote_count\", 0)}  outliers={a.get(\"outlier_count\",0)}')
" 2>/dev/null

echo ""
echo "━━━ Per-agent confidence weights ━━━"
curl -s http://localhost:9020/agents 2>/dev/null \
    | ${PYTHON:-python} -c "
import sys, json
data = json.load(sys.stdin)
for a in data if isinstance(data, list) else data.get('agents', []):
    print(f'  {a.get(\"name\",\"?\"):20s}  conf={a.get(\"confidence\",0):.3f}  '
          f'votes={a.get(\"vote_count\",0):3d}  outliers={a.get(\"outlier_count\",0):2d}')
" 2>/dev/null || echo "  (no agent stats yet)"

# ── Phase 8: Custodian pool (data access counts) ──────────
echo ""
echo "━━━ Phase 8: Data pool (served to workers) ━━━"
curl -s http://localhost:9010/pool 2>/dev/null \
    | ${PYTHON:-python} -c "
import sys, json
data = json.load(sys.stdin)
for it in (data if isinstance(data,list) else data.get('pool',[])):
    print(f'  {it.get(\"name\",\"?\"):25s}  status={it.get(\"status\",\"?\"):10s}  '
          f'served={it.get(\"served_count\",0)}x')
" 2>/dev/null

# ── Running ───────────────────────────────────────────────
echo ""
echo "═══════════════════════════════════════════════════════"
echo "  Collective is running."
echo ""
echo "  Sentient   http://localhost:9001/health"
echo "  Custodian  http://localhost:9010/pool"
echo "  Oracle     http://localhost:9020/assessments"
echo "             http://localhost:9020/agents"
echo "  Architect  http://localhost:9005/catalog"
echo "  Emissary   http://localhost:8080/status          (Bearer demo-key)"
echo ""
echo "  Submit a program:"
echo "    curl -X POST http://localhost:9001/program \\"
echo "        -H 'Content-Type: text/plain' \\"
echo "        --data-binary @demos/fraud_detection.nml"
echo ""
echo "  Generate via Architect:"
echo "    curl -X POST http://localhost:9005/generate \\"
echo "        -H 'Content-Type: application/json' \\"
echo "        -d '{\"intent\": \"anomaly detection on sensor data\", \"features\": 4}'"
echo ""
echo "  Add a worker:"
echo "    bash demos/agent.sh worker --name w_4 --data demos/agent1.nml.data"
echo ""
echo "  Press Ctrl+C to stop."
echo "═══════════════════════════════════════════════════════"

# Restore strict mode for the wait loop — any unexpected error from this
# point is genuinely worth aborting on (and the EXIT trap will clean up).
set -e
wait

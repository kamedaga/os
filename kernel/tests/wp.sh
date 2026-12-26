#!/bin/sh
# 本体と同じCを検証し、セッションと診断ログは生成物用ディレクトリに置く。
set -eu
kernel=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
out="$kernel/../.artifacts/core/wp"
mkdir -p "$out"
cd "$out"

# 資源と参照
functions=generation_next,add,subtract,budget_fits,charge_commit,subset,lock_order
# 物理メモリと写像
functions=$functions,boot_capacity,span,partner,physical_overlaps,slot_location,page_zero,page_copy
functions=$functions,page_pin,page_pin_dma,page_cpu_pinned,page_ref,page_pinned
functions=$functions,vm_at,width,vm_index_at,valid_range,hardware_access,still_dirty
# 実行権と期限
functions=$functions,queue_next,queue_rebase,queue_advance,advance_runtime,sched_set_effective
functions=$functions,release_cpu,thread_paused,sched_due,sched_deadline,apic_countdown,task_result
# 通知、待機とIPC
functions=$functions,signal_visible,signal_post,signal_remove,claim,consume_bits
functions=$functions,ipc_fits,pipe_count,dependency_step,detach_reply
# ユーザー境界とデバイス
functions=$functions,user_address,canonical_base,valid_context,operation_key,user_range,device_contains
functions=$functions,irq_increment,irq_remaining,dma_fits,dma_permitted,dma_confirmed,dma_reserve

# CPU別キューは64バイト境界に配置する。拡張アラインメントを扱えるx86_64の機械定義を使う。
frama-c -machdep gcc_x86_64 -wp -wp-rte -wp-fct "$functions" -wp-prover qed,z3 \
    -wp-auto wp:range,wp:bitshift,wp:bitrange -wp-auto-width 64 "$kernel"/core/*.c "$kernel"/platform/bootstrap.c \
    "$kernel"/platform/x86_64/clock.c \
    > proof.log 2>&1 || { cat proof.log; exit 1; }
cat proof.log
# 証明が時間切れでもWPの終了値は成功になり得るため、証明済み件数を照合する。
# 関数名の変更で対象が消えても、残りだけの全件成功で通さない。
awk -v list="$functions" '
    /annotating function / {seen[$NF]++}
    /Proved goals:/ {found=1; if ($4 != $6 || $4 == 0) failed=1}
    END {
        n=split(list, names, ",")
        for (i=1; i<=n; i++)
            if (seen[names[i]] != 1) {
                print "Expected exactly one WP target for " names[i] > "/dev/stderr"
                failed=1
            }
        if (!found || failed) exit 1
    }' proof.log

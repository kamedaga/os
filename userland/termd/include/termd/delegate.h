#pragma once
/* TERM_OPENで新規masterを1回中継するための要求。 */
enum { TERM_DELEGATE_MASTER = 1 };

/* slave の初期ラベルは作成側と監督側の双方で照合する。 */
#define TERM_SLAVE_CONTEXT "system_u:object_r:pty_t"

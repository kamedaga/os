/* Asynchronous Linux handlers may reenter LPR. Defer delivery over every
 * runtime instruction, including startup, syscall patching and clock code. */
SECTIONS {
    HIDDEN(lpr_runtime_text_start = ADDR(.text));
    HIDDEN(lpr_runtime_text_end = ADDR(.text) + SIZEOF(.text));
}
INSERT AFTER .text;

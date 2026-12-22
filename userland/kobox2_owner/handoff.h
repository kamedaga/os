#pragma once
#include "../kobox2_adapter/ipc.h"

/* storage_boot → root → ストレージ所有者だけが受け取る。通常起動や
 * 再起動ではこの組を渡さず、BootFS とデバイスから起動する。 */
enum { PH_MOUNT_TASK = 9, PH_MOUNT_PORT = 10 };
#define PH_MOUNT_RIGHTS (PACHA_R_WAIT | PACHA_R_INSPECT | PACHA_R_CONTROL)

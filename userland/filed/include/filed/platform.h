#pragma once

#ifdef FILED_SUBSCRIPTION
#include <pacha/native.h>
typedef int pacha_fd_t;
#define filed_close_fd pacha_sys_fd_close
#else
#include <pacha/abi.h>
#define filed_close_fd pacha_fd_close
#endif

#ifndef PACHA_ABI_FACTORY_H
#define PACHA_ABI_FACTORY_H
#include "base.h"
struct pacha_budget { uint64_t bytes, pages; };
struct pacha_derive { struct pacha_budget limit; uint64_t rights; };
struct pacha_budget_info { struct pacha_budget limit, used, pending, delegated; };
#endif

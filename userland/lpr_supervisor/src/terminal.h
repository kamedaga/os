#pragma once
#include "jobs.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/pty_service.h"

struct capsule_spec;
int grant_stdio(struct capsule_spec *, bool terminal, bool linux_input);
int terminal_stops_output(void);
int terminal_bind(struct jobs *);
int terminal_access(const struct jobs *, const struct file_credentials *, const char *);
int terminal_metadata(struct jobs *, const struct file_credentials *,
                      struct lprs_request, struct lprs_response *);
int terminal_request(struct jobs *, const struct file_credentials *,
                     struct term_request *, struct term_reply *);
int terminal_label(struct jobs *, const struct file_credentials *,
                   struct lprs_request, const struct pacha_message *);

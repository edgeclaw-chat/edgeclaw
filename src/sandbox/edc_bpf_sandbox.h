#ifndef __BC_BPF_SANDBOX_H__
#define __BC_BPF_SANDBOX_H__

#include <stdbool.h>

bool edc_bpf_sandbox_apply_ex(const char *sandbox_root, bool block_metadata);

bool edc_bpf_sandbox_apply(const char *sandbox_root);

#endif

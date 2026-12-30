/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

struct mfrp_pass;
struct mfrp_ticket;
/* mfcs_bindings.queue_behind when all writable buffers live on the GPU.
 * No host mirror needs copying back before dispatch returns. */
enum { MALI_QUEUE_GPU_BUFFERS = 2 };
/* Only for command buffers whose BO owners wait for queued accesses before reuse or destruction. */
/* Keep recording a desktop pass while its shaders translate. Translation must finish
 * before collecting the pass bindings or admitting any of its draws. */
void mali_batch_prepare(struct mfrp_pass *pass);
void mali_batch_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket);
void mali_batch_commit(struct mfrp_ticket *ticket);

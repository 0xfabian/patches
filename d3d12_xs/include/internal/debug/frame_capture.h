#ifndef D3D12_XS_DEBUG_FRAME_CAPTURE_H
#define D3D12_XS_DEBUG_FRAME_CAPTURE_H

#include "internal/types.h"

/* Internal entry points owned by debug/frame_capture.c. */
D3D12_INTERNAL void fc_list_begin(struct xbox_command_list *l);
D3D12_INTERNAL void fc_draw(struct xbox_command_list *l, const void *caller, const char *kind,
                            uint32_t x, uint32_t y, uint32_t z, int32_t base_vertex, uint32_t first_instance,
                            const struct xbox_command_signature *signature, struct xbox_resource *args,
                            uint64_t arg_offset, struct xbox_resource *counts, uint64_t count_offset);
D3D12_INTERNAL void fc_aux(struct xbox_command_list *l, const char *kind, const void *data, size_t size,
                           uint64_t a, uint64_t b, uint64_t c);
D3D12_INTERNAL void fc_snapshot_list(struct queue_submission_list *dst, const struct xbox_command_list *src);
D3D12_INTERNAL void fc_enqueue(struct xbox_command_queue *q, struct queue_job *job);
D3D12_INTERNAL void fc_worker(struct xbox_command_queue *q, const struct queue_job *job, bool done);
D3D12_INTERNAL void fc_mapping(struct xbox_command_queue *q, const struct xbox_page_mapping *p, size_t n);

#endif

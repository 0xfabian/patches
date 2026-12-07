#ifndef D3D12_XS_DEBUG_HUD_H
#define D3D12_XS_DEBUG_HUD_H

#include "internal/types.h"

/* Internal entry points owned by debug/hud.c. */
D3D12_INTERNAL void hud_record_rejection(enum hud_reject_kind kind);
D3D12_INTERNAL void hud_record_mesh_call(bool indirect);
D3D12_INTERNAL void hud_record_filter(enum hud_filter_kind filter);
D3D12_INTERNAL void hud_record_candidate(void);
D3D12_INTERNAL void hud_record_format(unsigned format, bool rejected);
D3D12_INTERNAL void hud_record_indirect_draw(void);
D3D12_INTERNAL void hud_commit_sample(const struct hud_sample *sample);
D3D12_INTERNAL uint64_t hud_now_ns(void);
D3D12_INTERNAL void hud_present_completed(uint64_t now);
D3D12_INTERNAL struct hud_sample hud_read_sample(void);
D3D12_INTERNAL void debug_hud_record(struct vulkan_command_segment *segment,
                                     struct vulkan_image_backing *target, unsigned mode,
                                     bool debug_shown, bool integrated, uint64_t draws,
                                     uint64_t triangles, const struct hud_sample *sample);
D3D12_INTERNAL void hud_record_mesh_pass(const struct xbox_command_list *list, bool indirect);

#endif

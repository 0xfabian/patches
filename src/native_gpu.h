#ifndef LOADER_NATIVE_GPU_H
#define LOADER_NATIVE_GPU_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* All interfaces here are host ABI. Guest VAs are NEVER native GPU VAs. */
struct ng_queue;
struct ng_record;
struct ng_image;
struct ng_buffer { uint64_t va; uint32_t size; void *cpu; };
struct ng_rect { int32_t left,top,right,bottom; };
struct ng_viewport { float x,y,w,h,minz,maxz; };
struct ng_image_desc { uint64_t address; uint32_t width,height,format,flags; uint16_t levels,layers; uint32_t samples; };
typedef bool (*ng_read_fn)(void *,uint64_t,void *,size_t);
/* Native instance is shared across queues. WSI extension list from SDL. */
bool ng_init(bool headless);
struct ng_queue *ng_queue_create(unsigned type);
void ng_queue_destroy(struct ng_queue *);
bool ng_queue_idle(struct ng_queue *);
/* Native record owns an allocator and list; refs survive guest Reset. */
struct ng_record *ng_record_create(unsigned type);
void ng_record_retain(struct ng_record *);
void ng_record_release(struct ng_record *);
bool ng_record_close(struct ng_record *);
bool ng_record_submit(struct ng_queue *,struct ng_record *);
bool ng_record_has_work(const struct ng_record *);
struct ng_buffer ng_upload(struct ng_record *,size_t);
struct ng_buffer ng_guest_upload(struct ng_record *,void *,ng_read_fn,uint64_t,size_t);
bool ng_upload_read_later(struct ng_record *,void *,ng_read_fn,uint64_t,void *,size_t);
struct ng_image *ng_image_create(const struct ng_image_desc *);
void ng_image_retain(struct ng_image *);
void ng_image_release(struct ng_image *);
/* Returns persistent texture version; format stays native DXGI (including BC). */
struct ng_image *ng_texture(struct ng_record *,const struct ng_image_desc *,const void *,size_t,size_t);
struct ng_image *ng_dynamic_texture(struct ng_record *,const struct ng_image_desc *,void *,ng_read_fn,uint64_t,size_t);
/* Texture selector mapping in D3D12 encoding (0x1688 = identity). */
struct ng_sample { struct ng_image *image; unsigned mapping; };
struct ng_draw {
    struct ng_image *target;
    struct ng_image *depth;
    struct ng_sample textures[3];
    struct ng_buffer vb, ib, constants;
    struct ng_viewport viewport;
    struct ng_rect scissor;
    unsigned mode,blend,topology,stride,cb_bytes;
    unsigned count,instances,first,first_instance,index_format;
    int32_t base;
    bool indexed,rect;
    unsigned position_offset,position_stride,color_offset;
};
bool ng_draw(struct ng_record *,const struct ng_draw *);
bool ng_clear(struct ng_record *,struct ng_image *,const float[4],unsigned,const struct ng_rect *);
bool ng_clear_depth(struct ng_record *,struct ng_image *,unsigned,float,uint8_t,unsigned,const struct ng_rect *);
bool ng_copy_image(struct ng_record *,struct ng_image *,struct ng_image *);
bool ng_present(struct ng_queue *,struct ng_image *);
#ifdef NG_TEST
bool ng_test_pixel(struct ng_queue *,struct ng_image *,unsigned,unsigned,unsigned char[4]);
#endif
#endif

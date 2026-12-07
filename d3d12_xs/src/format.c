#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/format.h"

VkFormat vulkan_format_from_dxgi(unsigned f)
{
    switch (f) {
    case 2:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 10:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 11:
        return VK_FORMAT_R16G16B16A16_UNORM;
    case 16:
        return VK_FORMAT_R32G32_SFLOAT;
    case 24:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 26:
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 28:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case 29:
        return VK_FORMAT_R8G8B8A8_SRGB;
    case 34:
        return VK_FORMAT_R16G16_SFLOAT;
    case 35:
        return VK_FORMAT_R16G16_UNORM;
    case 40:
        return VK_FORMAT_D32_SFLOAT;
    case 41:
        return VK_FORMAT_R32_SFLOAT;
    case 42:
        return VK_FORMAT_R32_UINT;
    case 45:
        return VK_FORMAT_D24_UNORM_S8_UINT;
    case 49:
        return VK_FORMAT_R8G8_UNORM;
    case 54:
        return VK_FORMAT_R16_SFLOAT;
    case 55:
        return VK_FORMAT_D16_UNORM;
    case 56:
        return VK_FORMAT_R16_UNORM;
    case 57:
        return VK_FORMAT_R16_UINT;
    case 58:
        return VK_FORMAT_R16_SNORM;
    case 61:
    case 65:
        return VK_FORMAT_R8_UNORM;
    case 71:
        return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 72:
        return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case 74:
        return VK_FORMAT_BC2_UNORM_BLOCK;
    case 75:
        return VK_FORMAT_BC2_SRGB_BLOCK;
    case 77:
        return VK_FORMAT_BC3_UNORM_BLOCK;
    case 78:
        return VK_FORMAT_BC3_SRGB_BLOCK;
    case 80:
        return VK_FORMAT_BC4_UNORM_BLOCK;
    case 81:
        return VK_FORMAT_BC4_SNORM_BLOCK;
    case 83:
        return VK_FORMAT_BC5_UNORM_BLOCK;
    case 84:
        return VK_FORMAT_BC5_SNORM_BLOCK;
    case 87:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case 91:
        return VK_FORMAT_B8G8R8A8_SRGB;
    case 95:
        return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 96:
        return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case 98:
        return VK_FORMAT_BC7_UNORM_BLOCK;
    case 99:
        return VK_FORMAT_BC7_SRGB_BLOCK;
    case 3:
        return VK_FORMAT_R32G32B32A32_UINT;
    case 4:
        return VK_FORMAT_R32G32B32A32_SINT;
    case 12:
        return VK_FORMAT_R16G16B16A16_UINT;
    case 13:
        return VK_FORMAT_R16G16B16A16_SNORM;
    case 14:
        return VK_FORMAT_R16G16B16A16_SINT;
    case 17:
        return VK_FORMAT_R32G32_UINT;
    case 18:
        return VK_FORMAT_R32G32_SINT;
    case 25:
        return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 30:
        return VK_FORMAT_R8G8B8A8_UINT;
    case 31:
        return VK_FORMAT_R8G8B8A8_SNORM;
    case 32:
        return VK_FORMAT_R8G8B8A8_SINT;
    case 36:
        return VK_FORMAT_R16G16_UINT;
    case 37:
        return VK_FORMAT_R16G16_SNORM;
    case 38:
        return VK_FORMAT_R16G16_SINT;
    case 43:
        return VK_FORMAT_R32_SINT;
    case 50:
        return VK_FORMAT_R8G8_UINT;
    case 51:
        return VK_FORMAT_R8G8_SNORM;
    case 52:
        return VK_FORMAT_R8G8_SINT;
    case 59:
        return VK_FORMAT_R16_SINT;
    case 62:
        return VK_FORMAT_R8_UINT;
    case 63:
        return VK_FORMAT_R8_SNORM;
    case 64:
        return VK_FORMAT_R8_SINT;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

/* DXGI view compatibility families. Do not mix depth/stencil and color aspects. */
unsigned dxgi_format_family(unsigned format)
{
    if (format >= 1 && format <= 4)
        return 1;
    if (format >= 9 && format <= 14)
        return 9;
    if (format >= 15 && format <= 18)
        return 15;
    if (format >= 23 && format <= 25)
        return 23;
    if (format >= 27 && format <= 32)
        return 27;
    if (format >= 33 && format <= 38)
        return 33;
    if (format == 39 || (format >= 41 && format <= 43))
        return 39;
    if (format >= 48 && format <= 52)
        return 48;
    if (format == 53 || (format >= 54 && format <= 59 && format != 55))
        return 53;
    if (format >= 60 && format <= 64)
        return 60;
    if (format >= 70 && format <= 72)
        return 70;
    if (format >= 73 && format <= 75)
        return 73;
    if (format >= 76 && format <= 78)
        return 76;
    if (format >= 79 && format <= 81)
        return 79;
    if (format >= 82 && format <= 84)
        return 82;
    if (format == 87 || format == 90 || format == 91)
        return 90;
    if (format >= 94 && format <= 96)
        return 94;
    if (format >= 97 && format <= 99)
        return 97;
    return 0;
}

bool dxgi_views_compatible(unsigned resource_format, unsigned view_format)
{
    unsigned family = dxgi_format_family(resource_format);
    return resource_format == view_format ||
           (family != 0 && family == dxgi_format_family(view_format));
}

bool vulkan_format_is_uint(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R32_UINT:
        return true;
    default:
        return false;
    }
}

bool vulkan_format_is_sint(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

bool vulkan_format_is_integer(VkFormat format)
{
    return vulkan_format_is_uint(format) || vulkan_format_is_sint(format);
}

bool vulkan_format_is_srgb(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
        return true;
    default:
        return false;
    }
}

unsigned dxgi_format_block_bytes(unsigned f, bool *bc)
{
    *bc = false;
    switch (f) {
    case 71:
    case 72:
    case 80:
    case 81:
        *bc = true;
        return 8;
    case 74:
    case 75:
    case 77:
    case 78:
    case 83:
    case 84:
    case 95:
    case 96:
    case 98:
    case 99:
        *bc = true;
        return 16;
    case 62:
    case 63:
    case 64:
    case 61:
    case 65:
        return 1;
    case 50:
    case 51:
    case 52:
    case 59:
    case 49:
    case 55:
    case 54:
    case 56:
    case 57:
    case 58:
        return 2;
    case 3:
    case 4:
    case 2:
        return 16;
    case 12:
    case 13:
    case 14:
    case 17:
    case 18:
    case 10:
    case 11:
    case 16:
        return 8;
    case 24:
    case 25:
    case 30:
    case 31:
    case 32:
    case 36:
    case 37:
    case 38:
    case 43:
    case 26:
    case 28:
    case 29:
    case 34:
    case 35:
    case 40:
    case 41:
    case 42:
    case 45:
    case 87:
    case 91:
        return 4;
    default:
        return 0;
    }
}

unsigned image_mip_extent(unsigned extent, unsigned mip)
{
    if (mip >= 32)
        return 1;
    extent >>= mip;
    return extent ? extent : 1;
}

unsigned image_mip_count(const struct vulkan_image_desc *description)
{
    return description->levels ? description->levels : 1;
}

bool image_mip_rows(const struct vulkan_image_desc *description, unsigned mip,
                    size_t *row_bytes, size_t *rows)
{
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(description->format, &compressed);
    if (!bytes || mip >= image_mip_count(description))
        return false;
    unsigned width = image_mip_extent(description->width, mip);
    unsigned height = image_mip_extent(description->height, mip);
    *row_bytes = (size_t)(compressed ? (width + 3u) / 4u : width) * bytes;
    *rows = compressed ? (height + 3u) / 4u : height;
    return *row_bytes && *rows <= MAX_IMAGE_BYTES / *row_bytes;
}

bool format_block_info(uint32_t format, struct d3d12_format_block *block)
{
    if (format >= 1 && format <= 4)
        *block = (struct d3d12_format_block){1, 1, 16};
    else if (format >= 5 && format <= 8)
        *block = (struct d3d12_format_block){1, 1, 12};
    else if (format >= 9 && format <= 22)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if ((format >= 23 && format <= 47) || format == 67 || (format >= 87 && format <= 93) ||
             format == 100 || format == 101)
        *block = (struct d3d12_format_block){1, 1, 4};
    else if ((format >= 48 && format <= 52) || (format >= 53 && format <= 59) || format == 85 ||
             format == 86 || (format >= 114 && format <= 115))
        *block = (struct d3d12_format_block){1, 1, 2};
    else if ((format >= 60 && format <= 65) || (format >= 111 && format <= 113))
        *block = (struct d3d12_format_block){1, 1, 1};
    else if (format == 66)
        *block = (struct d3d12_format_block){8, 1, 1};
    else if (format == 68 || format == 69 || format == 107)
        *block = (struct d3d12_format_block){2, 1, 4};
    else if (format == 102)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if (format == 108 || format == 109)
        *block = (struct d3d12_format_block){2, 1, 8};
    else if ((format >= 70 && format <= 72) || (format >= 79 && format <= 81))
        *block = (struct d3d12_format_block){4, 4, 8};
    else if ((format >= 73 && format <= 78) || (format >= 82 && format <= 84) ||
             (format >= 94 && format <= 99))
        *block = (struct d3d12_format_block){4, 4, 16};
    else
        return false;

    return true;
}

bool multiply_u64(uint64_t *value, uint64_t factor)
{
    if (factor != 0 && *value > UINT64_MAX / factor)
        return false;

    *value *= factor;
    return true;
}

bool add_u64(uint64_t *value, uint64_t amount)
{
    if (*value > UINT64_MAX - amount)
        return false;

    *value += amount;
    return true;
}

bool align_up_u64(uint64_t value, uint64_t alignment, uint64_t *result)
{
    uint64_t remainder = value % alignment;

    if (remainder != 0 && value > UINT64_MAX - (alignment - remainder))
        return false;

    *result = remainder == 0 ? value : value + alignment - remainder;
    return true;
}

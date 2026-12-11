#ifndef RADRAY_CORE_PIXEL_LOCAL_HLSLI
#define RADRAY_CORE_PIXEL_LOCAL_HLSLI

#include <core/platform.hlsli>

// Prefix declarations with VK_BINDING(binding, set). The slot indexes the
// current subpass input list independently of that descriptor location.
#if defined(RR_USE_INPUT_ATTACHMENT)
#define RR_PIXEL_LOCAL(type, name, slot, reg) [[vk::input_attachment_index(slot)]] SubpassInput<type> name : register(reg)
#define RR_PIXEL_LOCAL_ARRAY(type, name, slot, reg) RR_PIXEL_LOCAL(type, name, slot, reg)
#define RR_PIXEL_LOCAL_MS(type, name, samples, slot, reg) [[vk::input_attachment_index(slot)]] SubpassInputMS<type> name : register(reg)
#define RR_PIXEL_LOCAL_MS_ARRAY(type, name, samples, slot, reg) RR_PIXEL_LOCAL_MS(type, name, samples, slot, reg)
#define RR_LOAD_PIXEL_LOCAL(tex, pos) (tex).SubpassLoad()
#define RR_LOAD_PIXEL_LOCAL_ARRAY(tex, pos) (tex).SubpassLoad()
#define RR_LOAD_PIXEL_LOCAL_MS(tex, pos, sampleIndex) (tex).SubpassLoad(sampleIndex)
#define RR_LOAD_PIXEL_LOCAL_MS_ARRAY(tex, pos, sampleIndex) (tex).SubpassLoad(sampleIndex)
#else
#define RR_PIXEL_LOCAL(type, name, slot, reg) Texture2D<type> name : register(reg)
#define RR_PIXEL_LOCAL_ARRAY(type, name, slot, reg) Texture2DArray<type> name : register(reg)
#define RR_PIXEL_LOCAL_MS(type, name, samples, slot, reg) Texture2DMS<type, samples> name : register(reg)
#define RR_PIXEL_LOCAL_MS_ARRAY(type, name, samples, slot, reg) Texture2DMSArray<type, samples> name : register(reg)
// Views select one mip and one layer. Both coordinates are relative to that view.
#define RR_LOAD_PIXEL_LOCAL(tex, pos) (tex).Load(int3(int2((pos).xy), 0))
#define RR_LOAD_PIXEL_LOCAL_ARRAY(tex, pos) (tex).Load(int4(int2((pos).xy), 0, 0))
#define RR_LOAD_PIXEL_LOCAL_MS(tex, pos, sampleIndex) (tex).Load(int2((pos).xy), (sampleIndex))
#define RR_LOAD_PIXEL_LOCAL_MS_ARRAY(tex, pos, sampleIndex) (tex).Load(int3(int2((pos).xy), 0), (sampleIndex))
#endif

#endif

#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_shader_atomic_int64 : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_control_flow_attributes : require
#define SHARC_ENABLE_GLSL 1
#define HASH_GRID_ENABLE_64_BIT_ATOMICS 1
#define SHARC_ENABLE_RESPONSIVE_LIGHTING 0
#include "SharcGlslHelpers.h"
#include "SharcCommon.h"

layout(push_constant) uniform CacheAddresses {
    uint64_t keys, accumulated, resolved;
    uint capacity;
} cache;
SharcParameters cacheParameters(vec3 camera) {
    SharcParameters p;
    p.hashGridParameters = HashGridParameters(camera, 2., 16., 0.);
    p.hashGridData.capacity = cache.capacity;
    p.hashGridData.hashEntriesBuffer = RWStructuredBuffer_uint64_t(cache.keys);
    p.accumulationBuffer = RWStructuredBuffer_SharcAccumulationData(cache.accumulated);
    p.resolvedBuffer = RWStructuredBuffer_SharcPackedData(cache.resolved);
    p.radianceScale = 1000.;
    return p;
}

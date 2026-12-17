// The runtime's encoding of recorded graphics commands, shared by the recorder and queue (nvncmd.c), the
// renderer and the trace writer.
//
//   command memory   a run of 8-byte words. A command is one header word followed by its payload; a zero word
//                    ends a run. Header: operation in bits 0-15, length in words including the header in bits
//                    16-31, a 32-bit argument in bits 32-63.
//   control memory   one Node for every run a recording used. A command handle is the address of a
//                    recording's first Node.
//
// Payloads, by operation ("arg" is the header's argument; pair(a, b) is a | b << 32):
//   BindBlendState, BindChannelMaskState, BindColorState, BindDepthStencilState, BindMultisampleState,
//   BindPolygonState          the state object's bytes (nvn.h), zero padded
//   BindVertexAttribState     arg = count; count VertexAttribState (4 bytes each)
//   BindVertexStreamState     arg = count; count VertexStreamState (8 bytes each)
//   BindProgram               arg = stage bits; [0] = Program *
//   BindVertexBuffers         [0] = pair(first, count); then count BufferRange
//   BindUniformBuffers, BindStorageBuffers   arg = stage; [0] = pair(first, count); then count BufferRange
//   BindImages, BindSeparateTextures, BindSeparateSamplers   arg = stage; [0] = pair(first, count); then count
//                             handles (texture ID in the low 20 bits, sampler ID above them)
//   SetRenderTargets          arg = color count; count + 1 targets (TARGET_WORDS each), the last the depth target
//   SetViewports              arg = count; [0] = first; then count * 4 floats (x, y, width, height)
//   SetScissor                [0] = pair(x, y); [1] = pair(width, height)
//   SetDepthRange             [0] = pair(near bits, far bits)
//   SetDepthBounds            arg = enable; [0] = pair(near bits, far bits)
//   SetBlendColor             four floats
//   SetStencilMask, SetStencilRef, SetStencilValueMask   arg = faces (1 front, 2 back); [0] = value
//   SetPatchSize              arg = size
//   SetPolygonOffsetClamp     [0] = pair(factor bits, units bits); [1] = clamp bits
//   SetCopyRowStride          [0] = stride
//   SetTexturePool, SetSamplerPool   [0] = DescriptorPool *
//   SetShaderScratchMemory    [0] = MemoryPool *; [1] = offset; [2] = size
//   ClearColor                arg = target index; [0] = channel mask; then four floats
//   ClearDepthStencil         arg = depth mask; [0] = pair(depth bits, stencil); [1] = stencil mask
//   ClearTexture, ClearTextureui   arg = mask; target; region (REGION_WORDS); 16 bytes of color
//   CopyBufferToBuffer        arg = flags; [0] = source; [1] = destination; [2] = size
//   CopyBufferToTexture, CopyTextureToBuffer   arg = flags; [0] = buffer address; target; region
//   CopyTextureToTexture      arg = flags; source target; source region; destination target; destination region
//   DownsampleTextureView, TiledDownsampleTextureView   source target; destination target
//   DispatchCompute           [0] = pair(x, y); [1] = z
//   DispatchComputeIndirect   [0] = address of the arguments
//   DrawArrays                arg = primitive; [0] = pair(first, count)
//   DrawElementsInstanced     arg = primitive | index type << 8; [0] = pair(count, instance count);
//                             [1] = address of the indices; [2] = pair(base vertex, base instance)
//   MultiDrawArraysIndirectCount     arg = primitive; [0] = draws; [1] = draw count address;
//                             [2] = pair(max draw count, stride)
//   MultiDrawElementsIndirectCount   arg = primitive | index type << 8; [0] = indices; [1] = draws;
//                             [2] = draw count address; [3] = pair(max draw count, stride)
//   Barrier                   arg = bits
//   ReportCounter             arg = counter; [0] = destination address (16 bytes are written)
//   ResetCounter              arg = counter
//   SignalEvent               arg = value; [0] = Event *; [1] = mode | location << 8 | flags << 32
//   WaitEvent                 arg = value; [0] = Event *; [1] = mode
//   WaitSync                  [0] = Sync *
//   UpdateUniformBuffer       arg = size; [0] = destination address; then the bytes
//   InsertDebugMarker, PushDebugGroup   arg = domain; the label, NUL terminated
#ifndef RUNTIME_NVNCMD_H
#define RUNTIME_NVNCMD_H

#include "nvn.h"
#include <string.h>

enum { NODE_MAGIC = 0x6e766e63 }; // "nvnc"

typedef struct Node {
	uint32_t magic;
	const uint64_t *run; // NULL for a recording without commands
	struct Node *next;
} Node;

// X(operation, name as written in a command dump). Operation 0 ends a run.
#define OPERATIONS(X)                                                                                              \
	X(BIND_BLEND_STATE, "BindBlendState") X(BIND_CHANNEL_MASK_STATE, "BindChannelMaskState")                        \
	X(BIND_COLOR_STATE, "BindColorState") X(BIND_DEPTH_STENCIL_STATE, "BindDepthStencilState")                      \
	X(BIND_MULTISAMPLE_STATE, "BindMultisampleState") X(BIND_POLYGON_STATE, "BindPolygonState")                     \
	X(BIND_VERTEX_ATTRIB_STATE, "BindVertexAttribState") X(BIND_VERTEX_STREAM_STATE, "BindVertexStreamState")       \
	X(BIND_PROGRAM, "BindProgram") X(BIND_VERTEX_BUFFERS, "BindVertexBuffers")                                      \
	X(BIND_UNIFORM_BUFFERS, "BindUniformBuffers") X(BIND_STORAGE_BUFFERS, "BindStorageBuffers")                     \
	X(BIND_IMAGES, "BindImages") X(BIND_SEPARATE_TEXTURES, "BindSeparateTextures")                                  \
	X(BIND_SEPARATE_SAMPLERS, "BindSeparateSamplers") X(SET_RENDER_TARGETS, "SetRenderTargets")                     \
	X(SET_VIEWPORTS, "SetViewports") X(SET_SCISSOR, "SetScissor") X(SET_DEPTH_RANGE, "SetDepthRange")               \
	X(SET_DEPTH_BOUNDS, "SetDepthBounds") X(SET_BLEND_COLOR, "SetBlendColor") X(SET_STENCIL_MASK, "SetStencilMask") \
	X(SET_STENCIL_REF, "SetStencilRef") X(SET_STENCIL_VALUE_MASK, "SetStencilValueMask")                            \
	X(SET_PATCH_SIZE, "SetPatchSize") X(SET_POLYGON_OFFSET_CLAMP, "SetPolygonOffsetClamp")                          \
	X(SET_COPY_ROW_STRIDE, "SetCopyRowStride") X(SET_TEXTURE_POOL, "SetTexturePool")                                \
	X(SET_SAMPLER_POOL, "SetSamplerPool") X(SET_SHADER_SCRATCH_MEMORY, "SetShaderScratchMemory")                    \
	X(CLEAR_COLOR, "ClearColor")                                                                                 \
	X(CLEAR_DEPTH_STENCIL, "ClearDepthStencil") X(CLEAR_TEXTURE, "ClearTexture") X(CLEAR_TEXTURE_UI, "ClearTextureui") \
	X(COPY_BUFFER_TO_BUFFER, "CopyBufferToBuffer") X(COPY_BUFFER_TO_TEXTURE, "CopyBufferToTexture")                 \
	X(COPY_TEXTURE_TO_BUFFER, "CopyTextureToBuffer") X(COPY_TEXTURE_TO_TEXTURE, "CopyTextureToTexture")             \
	X(DOWNSAMPLE_TEXTURE_VIEW, "DownsampleTextureView") X(TILED_DOWNSAMPLE_TEXTURE_VIEW, "TiledDownsampleTextureView") \
	X(DISPATCH_COMPUTE, "DispatchCompute") X(DISPATCH_COMPUTE_INDIRECT, "DispatchComputeIndirect")                  \
	X(DRAW_ARRAYS, "DrawArrays") X(DRAW_ELEMENTS_INSTANCED, "DrawElementsInstanced")                                \
	X(MULTI_DRAW_ARRAYS_INDIRECT_COUNT, "MultiDrawArraysIndirectCount")                                             \
	X(MULTI_DRAW_ELEMENTS_INDIRECT_COUNT, "MultiDrawElementsIndirectCount") X(BARRIER, "Barrier")                   \
	X(REPORT_COUNTER, "ReportCounter") X(RESET_COUNTER, "ResetCounter") X(SIGNAL_EVENT, "SignalEvent")              \
	X(WAIT_EVENT, "WaitEvent") X(WAIT_SYNC, "WaitSync") X(UPDATE_UNIFORM_BUFFER, "UpdateUniformBuffer")             \
	X(INSERT_DEBUG_MARKER, "InsertDebugMarker") X(PUSH_DEBUG_GROUP, "PushDebugGroup") X(POP_DEBUG_GROUP, "PopDebugGroup")

#define X(operation, name) OP_##operation,
enum { OP_END_OF_RUN, OPERATIONS(X) OP_COUNT };
#undef X

// DrawArraysIndirect has four words, DrawElementsIndirect five. The last
// word in either layout is baseInstance; firstIndex counts indices, not bytes.
typedef struct {
	uint64_t address, indices;
	uint32_t count, stride, record_bytes, index_bytes;
} IndirectBatch;

static inline bool indirect_batch(IndirectBatch *b, unsigned op, uint32_t argument, const uint64_t *payload) {
	bool indexed = op == OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT;
	if (indexed && ((argument >> 8) > 2 || !payload[0])) return false;
	const uint64_t *p = payload + indexed;
	uint32_t limit = (uint32_t)p[2];
	*b = (IndirectBatch){.address = p[0], .indices = indexed ? payload[0] : 0, .stride = p[2] >> 32,
		.record_bytes = indexed ? 20 : 16, .index_bytes = indexed ? 1u << (argument >> 8) : 0};
	if (!b->stride) b->stride = b->record_bytes;
	if (!limit) return true;
	if (!p[0] || !p[1] || limit > INT32_MAX || b->stride < b->record_bytes || b->stride % 4 || b->stride > INT32_MAX) return false;
	memcpy(&b->count, (const void *)(uintptr_t)p[1], sizeof b->count);
	if (b->count > limit) b->count = limit;
	return b->address <= UINT64_MAX - (uint64_t)b->count * b->stride;
}

static inline uint64_t indirect_record(const IndirectBatch *b, uint32_t i, uint32_t words[5]) {
	uint64_t at = b->address + (uint64_t)i * b->stride;
	memcpy(words, (const void *)(uintptr_t)at, b->record_bytes);
	return at;
}

// A buffer range is an address and a size. Bindings of one and of several are recorded the same way:
// (first, count) and then the ranges.
typedef struct {
	uint64_t address, size;
} BufferRange;

// A texture and the view of it a command uses: four words, the texture and then the view (all zero when the
// command was given none).
enum { TARGET_WORDS = 4, REGION_WORDS = 3 };
_Static_assert(sizeof(TextureView) <= 24, "a texture view fits three words");

// Offset and size of a box of texels: x, y, z, width, height, depth.
typedef struct {
	int32_t box[6];
} CopyRegion;

#endif

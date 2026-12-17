// Records what the game submits to the graphics queue, with the memory the commands refer to, so a frame can
// be drawn again without the game (tools/replay.c).
//
// Memory is recorded by address, in whole 4096-byte pages, and the replaying process maps the pages at the
// same addresses: pointers in the commands and in the objects they name need no translation. A page is
// written again only when its bytes have changed since it was last written.
//
// File format, little endian: the 8 bytes "D2RGPU02", then records. A record is a header of four 64-bit
// words (kind, a, b, c) and, for PAGES only, a payload:
//   PAGES   a = address, b = size in bytes (a multiple of 4096); payload = the bytes
//   ZERO    a = address, b = size: pages that are all zero
//   SUBMIT  a = the command handle (address of the first Node). The memory records before it give the state
//           of memory when the commands ran.
//   PRESENT a = address of the presented Texture, b = frame number
//   CHANGED a = address of the MemoryPool, b = offset, c = size: the game told the driver it wrote this
//   POOLS   a = address of the texture DescriptorPool, b = of the sampler pool, as they are when recording
//           starts: commands before the first recorded frame set them
#ifndef RUNTIME_GPUTRACE_H
#define RUNTIME_GPUTRACE_H

#include "nvn.h"

enum { GPUTRACE_PAGES = 1, GPUTRACE_ZERO, GPUTRACE_SUBMIT, GPUTRACE_PRESENT, GPUTRACE_CHANGED, GPUTRACE_POOLS };
enum { GPUTRACE_PAGE = 4096 };
#define GPUTRACE_MAGIC "D2RGPU03"

// Starts writing `path`. Frames are counted from 0 by presents; submissions of frames first..last are recorded.
void gputrace_start(const char *path, uint64_t first_frame, uint64_t last_frame);
// True while the frame being built is one to record.
bool gputrace_recording(const Queue *queue);
// Call before the commands of a submission are carried out.
void gputrace_submit(const Queue *queue, int count, const uint64_t *handles);
// Call when the game presents; closes the file after the last frame.
void gputrace_present(const Queue *queue, const Texture *texture, const int crop[4]);
void gputrace_memory_changed(const MemoryPool *pool, size_t offset, size_t size);

#endif

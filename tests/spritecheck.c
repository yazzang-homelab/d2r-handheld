// Validate the same typed vertex/material layout the native 2D path consumes. No game data needed.
#include "../runtime/nvn.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Noreturn void rt_die(const char *fmt, ...) {
	fprintf(stderr, "unexpected runtime error: %s\n", fmt);
	abort();
}

int main(void) {
	Device d = {.magic = NVN_DEVICE_MAGIC};
	uint8_t pixels[128] = {0};
	MemoryPool p = {&d, pixels, sizeof pixels, 0};
	Texture dst = {&d, &p, 16, 64, {.format=37, .width=4, .height=4, .depth=1, .levels=1, .target=TARGET_2D}};
	Texture src = {&d, &p, 96, 4, {.format=1, .width=2, .height=2, .depth=1, .levels=1, .target=TARGET_2D}};
	TextureView view = {0};
	const float vertices[] = {-2,2,1,1,0, 2,2,1,0,0, -2,6,1,1,1, 2,6,1,0,1};
	const float matrix[] = {-.5,0,0,0, 0,.5,0,0, 0,0,1,0, 0,-2,0,1};
	float color[] = {1,0,0,1, 0,0,0,1};
	Queue q = {.device=&d, .colors={&dst}, .stride=20, .vertices=vertices, .vertex_bytes=sizeof vertices,
		.uniforms={matrix,color}, .uniform_bytes={sizeof matrix,sizeof color}, .shader=UINT64_C(0x457d658fec890b13)};
	pixels[96] = 255;
	pixels[97] = 128;
	pixels[99] = 64;
	nvn_draw_sprite(&q, &src, &view);
	assert(q.ui_target == &dst && q.sprites == 1 && q.samples_passed == 12);
	for (unsigned y = 0; y < 4; y++) for (unsigned x = 0; x < 4; x++) {
		const uint8_t *px = pixels + 16 + (4*y+x)*4;
		assert(px[0] == pixels[96 + 2*(y/2) + x/2]);
		assert(px[1] == 0 && px[2] == 0 && px[3] == px[0]);
	}
	q.shader = UINT64_C(0x7e00a344a1249596);
	q.has_scissor = true;
	q.scissor[0]=1; q.scissor[1]=1; q.scissor[2]=2; q.scissor[3]=1;
	color[0]=0; color[1]=1; color[3]=.5f;
	nvn_draw_sprite(&q, NULL, &view);
	assert(q.samples_passed == 14 && pixels[36] == 127 && pixels[37] == 128 && pixels[39] == 255);
	assert(pixels[40] == 64 && pixels[41] == 128 && pixels[43] == 192);
	assert(pixels[32] == 255 && pixels[33] == 0 && pixels[45] == 0);
	q.shader = UINT64_C(0x661771bbf872db1f);
	q.has_scissor = false;
	src.shape.format = 68;
	src.storage_size = 16;
	memset(pixels + 96, 0, 16);
	pixels[96] = 255;
	pixels[104] = 31; // opaque blue BC3 block
	color[0]=1; color[2]=1; color[3]=1;
	nvn_draw_sprite(&q, &src, &view);
	assert(q.samples_passed == 30);
	for (int n=16;n<80;n+=4) assert(!pixels[n] && !pixels[n+1] && pixels[n+2]==255 && pixels[n+3]==255);
	assert(!pixels[15] && !pixels[80]);
	puts("spritecheck ok");
}

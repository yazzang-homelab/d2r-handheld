// What the renderer leaves out: draws and dispatches whose results nothing looks at, and only those.
#include <assert.h>
#include "../runtime/gpu.c"

GlApi gl;
_Noreturn void rt_die(const char *fmt, ...) { (void)fmt; abort(); }

static Texture owners[8];
static GpuTexture textures[8];
static bool held; // the renderer holds storage for the textures that have a place
static int evicted;
static const Texture *last_evicted;
GpuTexture *gputex_find(const Texture *texture) {
	for (int i = 0; held && i < 8; i++)
		if (textures[i].owner == texture) return &textures[i];
	return NULL;
}
static void note_evicted(const Texture *texture) {
	gputex_find(texture)->owner = NULL;
	evicted++, last_evicted = texture;
}

static unsigned place(int i) {
	textures[i].owner = &owners[i];
	unsigned at = place_of_owner(&owners[i]);
	assert(at);
	return at;
}

// One command: writes `into` (replacing all of it or adding to it) after reading `from` (0: nothing).
static void command(unsigned into, bool replaces, unsigned from) {
	uint64_t reads[DRAWN_WORDS] = {0};
	if (from) mark(reads, from);
	wrote(into, COLOR_OR_DEPTH, replaces ? COLOR_OR_DEPTH : 0, NULL, "test");
	feed(&(Written){.place = {into}, .count = 1}, reads);
}

static void present(unsigned picture) {
	G.presented++;
	if (picture) mark(shown, picture);
	close_frame();
}

static void reset(void) {
	memset(drawn, 0, sizeof drawn);
	memset(textures, 0, sizeof textures);
	computed_count = 0;
	computed_bounds();
	G.presented = 0;
}

// Asks as a frame's first write does, which is where a draw decides.
static bool left_out(unsigned at, bool replaces) {
	wrote(at, COLOR_OR_DEPTH, replaces ? COLOR_OR_DEPTH : 0, NULL, "test");
	return unseen(at);
}

int main(void) {
	// A chain that ends in the picture is drawn; one that ends nowhere is left out after a while, all of it.
	reset();
	unsigned picture = place(0), scene = place(1), blur = place(2), unused = place(3);
	for (int frame = 0; frame < 3 * UNSEEN_FRAMES; frame++) {
		assert(!left_out(scene, true) && !left_out(picture, true));
		bool out = left_out(blur, true);
		assert(out == left_out(unused, true));
		// Made anew for UNSEEN_FRAMES frames, and then unread for as many more.
		assert(out == (frame >= 2 * UNSEEN_FRAMES));
		command(picture, true, scene);
		command(blur, true, scene);
		command(unused, true, blur);
		present(picture);
	}
	assert(left_out(blur, true) && left_out(unused, true));
	// Something reads the end of the chain again: from the next frame on all of it is drawn.
	command(picture, true, unused);
	command(unused, true, blur);
	command(blur, true, scene);
	present(picture);
	assert(!left_out(blur, true) && !left_out(unused, true));

	// A texture that frames add to keeps what it holds: never left out, and neither is what it is made from.
	reset();
	picture = place(0);
	unsigned cache = place(1), source = place(2);
	for (int frame = 0; frame < 4 * UNSEEN_FRAMES; frame++) {
		assert(!left_out(source, true) && !left_out(cache, false));
		command(cache, false, source);
		command(picture, true, 0);
		present(picture);
	}

	// A texture that is not written in every frame may be drawn once and read much later.
	reset();
	picture = place(0);
	unsigned portrait = place(1);
	for (int frame = 0; frame < 6 * UNSEEN_FRAMES; frame++) {
		if (frame % 2 == 0) assert(!left_out(portrait, true));
		command(picture, true, 0);
		present(picture);
	}

	// A frame that stops replacing a texture is drawn in full from its first write on.
	reset();
	picture = place(0), unused = place(1);
	for (int frame = 0; frame < 3 * UNSEEN_FRAMES; frame++) {
		command(unused, true, 0);
		command(picture, true, 0);
		present(picture);
	}
	assert(!left_out(unused, false));

	// Stencil and depth are replaced by a clear each, with stencil drawn in between.
	reset();
	unsigned depth = place(0);
	drawn[depth].stencil = true;
	wrote(depth, STENCIL, STENCIL, NULL, "clear");
	wrote(depth, STENCIL, 0, NULL, "draw");
	assert(drawn[depth].first == UNTOUCHED);
	wrote(depth, COLOR_OR_DEPTH, COLOR_OR_DEPTH, NULL, "clear");
	assert(drawn[depth].first == REPLACED);
	present(0);
	wrote(depth, STENCIL, STENCIL, NULL, "clear");
	wrote(depth, COLOR_OR_DEPTH, 0, NULL, "draw"); // depth still holds the frame before
	assert(drawn[depth].first == ADDED_TO);

	// A frame that renders into the corner of a target replaces it there: made anew while nothing goes beyond
	// the corner, added to as soon as something does.
	reset();
	unsigned target = place(0);
	owners[0].shape.width = 1280, owners[0].shape.height = 720;
	Reach corner = {960, 540, 1}, inside = {960, 540, 1}, whole = {1280, 720, 1}, speck = {64, 64, 1};
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &corner, "draw");
	assert(drawn[target].first == REPLACED && drawn[target].made[0] == 960 && drawn[target].made[1] == 540);
	wrote(target, COLOR_OR_DEPTH, 0, &inside, "draw");
	assert(drawn[target].first == REPLACED);
	wrote(target, COLOR_OR_DEPTH, 0, &whole, "draw"); // reaches what the frame before left outside the corner
	assert(drawn[target].first == ADDED_TO);
	present(0);
	assert(drawn[target].first == UNTOUCHED && !drawn[target].made[0]);
	// One that goes on to replace all of it is made anew all the same.
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &corner, "draw");
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &whole, "draw");
	assert(drawn[target].first == REPLACED && !drawn[target].made[0]);
	wrote(target, COLOR_OR_DEPTH, 0, &whole, "draw");
	assert(drawn[target].first == REPLACED);
	present(0);
	// A write anywhere after a corner is one beyond it.
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &corner, "draw");
	wrote(target, COLOR_OR_DEPTH, 0, NULL, "dispatch");
	assert(drawn[target].first == ADDED_TO);
	present(0);
	// A small part of a texture is a part of something kept, not a frame's resolution.
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &speck, "draw");
	assert(drawn[target].first == ADDED_TO);
	present(0);
	// Depth and stencil replaced in corners of two sizes: the smaller is what was made.
	drawn[target].stencil = true;
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &whole, "clear");
	wrote(target, STENCIL, STENCIL, &corner, "clear");
	assert(drawn[target].first == REPLACED && drawn[target].made[0] == 960);
	present(0);
	// A level below the first counts in its own texels: a whole level of an odd size is all of it, and a
	// corner of one is as wide as its texels say.
	owners[0].shape.width = 1281, owners[0].shape.height = 721;
	drawn[target].stencil = false;
	Reach level = {640 << 1, 360 << 1, 2}, half = {480 << 1, 270 << 1, 2}, edge = {481 << 1, 271 << 1, 2}, past = {482 << 1, 270 << 1, 2};
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &level, "draw");
	assert(drawn[target].first == REPLACED && !drawn[target].made[0]);
	present(0);
	wrote(target, COLOR_OR_DEPTH, COLOR_OR_DEPTH, &half, "draw");
	wrote(target, COLOR_OR_DEPTH, 0, &edge, "draw");
	assert(drawn[target].first == REPLACED);
	wrote(target, COLOR_OR_DEPTH, 0, &past, "draw");
	assert(drawn[target].first == ADDED_TO);

	// A texture nothing writes any more gives its place back after a while. One that frames made anew, the last
	// that wrote it too, lets go of its storage then, but not before nothing has read it for as long either;
	// one that was added to last, or drawn only once, keeps its storage.
	reset();
	held = true;
	evict_texture_fn = note_evicted;
	picture = place(0), cache = place(1);
	unsigned target_made_anew = place(2), still = place(3), baked = place(4);
	for (int frame = 0; frame < 2 * UNSEEN_FRAMES; frame++) {
		command(cache, false, 0);
		// One frame adds to a target on the way (the game changes the resolution it renders at); the last ones do not.
		command(target_made_anew, frame != UNSEEN_FRAMES + 2, 0);
		command(still, true, 0);
		if (!frame) command(baked, true, 0); // drawn once, to be read by frames that may come
		command(picture, true, target_made_anew);
		present(picture);
	}
	// The game stops drawing all three, and goes on showing `still` for a while.
	for (int frame = 0; frame <= PLACE_KEPT_FRAMES; frame++) {
		command(picture, true, still);
		present(picture);
	}
	assert(evicted == 1 && last_evicted == &owners[2]);
	assert(!drawn[cache].owner && !drawn[target_made_anew].owner && !drawn[baked].owner && drawn[still].owner == &owners[3]);
	assert(textures[1].owner && textures[4].owner);
	for (int frame = 0; frame <= PLACE_KEPT_FRAMES; frame++) {
		command(picture, true, 0);
		present(picture);
	}
	assert(evicted == 2 && last_evicted == &owners[3] && !drawn[still].owner && drawn[picture].owner);
	evict_texture_fn = NULL;
	held = false;

	// Memory a compute shader writes: looked at while no shader reads it (the game may), left out when its
	// only readers are, and read through an overlapping range.
	reset();
	picture = place(0), unused = place(1);
	unsigned results = memory_place(0x1000, 0x100), lights = memory_place(0x2000, 0x400), bounds = memory_place(0x3000, 0x40);
	assert(results && lights && bounds && memory_place(0x2000, 0x400) == lights);
	uint64_t reads[DRAWN_WORDS] = {0};
	memory_read(0x23f0, 0x20, reads);
	assert(reads[lights / 64] == UINT64_C(1) << lights % 64);
	memset(reads, 0, sizeof reads);
	memory_read(0x1ff0, 0x20, reads);
	assert(reads[lights / 64] == UINT64_C(1) << lights % 64);
	memset(reads, 0, sizeof reads);
	memory_read(0x2400, 0x100, reads);
	memory_read(0x1f00, 0x100, reads);
	assert(!reads[0] && !reads[1] && !reads[2] && !reads[3]);
	for (int frame = 0; frame < 3 * UNSEEN_FRAMES; frame++) {
		for (unsigned at = results; at <= bounds; at++) drawn[at].written = G.presented;
		command(results, true, 0);
		command(bounds, true, 0);
		// A second shader goes on from what the first left in `bounds`, writing it again along with `lights`.
		uint64_t both[DRAWN_WORDS] = {0};
		mark(both, bounds);
		mark(both, lights);
		wrote(lights, COLOR_OR_DEPTH, COLOR_OR_DEPTH, NULL, "test");
		feed(&(Written){.place = {lights, bounds}, .count = 2}, both);
		command(unused, true, lights);
		command(picture, true, 0);
		present(picture);
	}
	assert(!left_out(results, true) && left_out(lights, true) && left_out(bounds, true));

	// Memory that is written no more gives its place back.
	for (int frame = 0; frame <= COMPUTED_KEPT_FRAMES; frame++) present(0);
	assert(!computed_count && !drawn[results].size);
	puts("unseencheck ok");
}

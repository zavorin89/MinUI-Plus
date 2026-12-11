#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <msettings.h>

#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <libgen.h>
#include <time.h>
#include <sys/stat.h>
#include <errno.h>
#include <zlib.h>
#include <pthread.h>

#include "libretro.h"
#include "hwrender.h"
#include "defines.h"
#include "api.h"
#include "utils.h"
#include "scaler.h"
#include "ra.h"
#include "ra_cache.h" // RA_HARDCORE_PATH
#include "bgm.h"

///////////////////////////////////////

static SDL_Surface* screen;
static int quit = 0;
static int show_menu = 0;
static int simple_mode = 0;
static int thread_video = 0;
static int was_threaded = 0;
static int should_run_core = 1; // used by threaded video
static int frame_ready = 0; // threaded video: the core thread has a new frame in backbuffer (under core_mx)
static volatile int switcher_requested = 0; // threaded video: held MENU, for the main thread to save and leave
static int core_idle = 0; // threaded video: the core thread has seen should_run_core go to 0 and is between frames (under core_mx)

static pthread_t		core_pt;
static pthread_mutex_t	core_mx;
static pthread_cond_t	core_rq; // not sure this is required
static pthread_cond_t	core_go; // threaded video: should_run_core is 1 again (or it's quitting), for a paused core thread
static SDL_Surface*	backbuffer = NULL;
static void* coreThread(void *arg);

enum {
	SCALE_NATIVE,
	SCALE_ASPECT,
	SCALE_FULLSCREEN,
	SCALE_CROPPED,
	SCALE_COUNT,
};

// default frontend options
static int screen_scaling = SCALE_ASPECT;
static int screen_sharpness = SHARPNESS_SOFT;
static int screen_effect = EFFECT_NONE;
// vertical (arcade) games: the core asks for its picture to be turned (RETRO_ENVIRONMENT_SET_ROTATION, quarter turns
// counter-clockwise). Upright turns it here, a tall picture in the middle; Sideways leaves it filling the screen, for
// holding the A30 on its side, with the d-pad turned to match
static int core_rotation = 0;
enum { VERTICAL_UPRIGHT, VERTICAL_SIDEWAYS };
static int vertical_games = VERTICAL_UPRIGHT;
static char* vertical_labels[] = { "Upright", "Sideways", NULL };
// One rumble strength for every core that can rumble, scaled here so a number means the same on every system. Gambatte
// and PokeMini's own strength options are held at full (and hidden) so they don't scale it twice.
static int rumble_level = 7; // of 10
static char* rumble_level_labels[] = { "Off", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", NULL };
static int screen_border = 0;
static int prevent_tearing = 1; // lenient
static int show_debug = 0;
static int max_ff_speed = 3; // 4x
static int fast_forward = 0;
static int overclock = 3; // OVERCLOCK_AUTO
static int has_custom_controllers = 0;
static int gamepad_type = 0; // index in gamepad_labels/gamepad_values
static int downsample = 0; // set to 1 to convert from 8888 to 565

// these are no longer constants as of the RG CubeXX (even though they look like it)
static int DEVICE_WIDTH = 0; // FIXED_WIDTH;
static int DEVICE_HEIGHT = 0; // FIXED_HEIGHT;
static int DEVICE_PITCH = 0; // FIXED_PITCH;

GFX_Renderer renderer;

///////////////////////////////////////

static struct Core {
	int initialized;
	int need_fullpath;
	
	const char tag[8]; // eg. GBC
	const char name[128]; // eg. gambatte
	const char version[128]; // eg. Gambatte (v0.5.0-netlink 7e02df6)
	const char extensions[128]; // eg. gb|gbc|dmg
	
	const char config_dir[MAX_PATH]; // eg. /mnt/sdcard/.userdata/rg35xx/GB-gambatte
	const char states_dir[MAX_PATH]; // eg. /mnt/sdcard/.userdata/arm-480/GB-gambatte
	const char saves_dir[MAX_PATH]; // eg. /mnt/sdcard/Saves/GB
	const char bios_dir[MAX_PATH]; // eg. /mnt/sdcard/Bios/GB
	
	double fps;
	double sample_rate;
	double aspect_ratio;
	
	void* handle;
	void (*init)(void);
	void (*deinit)(void);
	
	void (*get_system_info)(struct retro_system_info *info);
	void (*get_system_av_info)(struct retro_system_av_info *info);
	void (*set_controller_port_device)(unsigned port, unsigned device);
	
	void (*reset)(void);
	void (*run)(void);
	size_t (*serialize_size)(void);
	bool (*serialize)(void *data, size_t size);
	bool (*unserialize)(const void *data, size_t size);
	bool (*load_game)(const struct retro_game_info *game);
	bool (*load_game_special)(unsigned game_type, const struct retro_game_info *info, size_t num_info);
	void (*unload_game)(void);
	unsigned (*get_region)(void);
	void *(*get_memory_data)(unsigned id);
	size_t (*get_memory_size)(unsigned id);
	
	retro_audio_buffer_status_callback_t audio_buffer_status; // set by cores that can skip frames (their Frameskip option)
} core;

///////////////////////////////////////
// based on picoarch/unzip.c

#define ZIP_HEADER_SIZE 30
#define ZIP_CHUNK_SIZE 65536
#define ZIP_LE_READ16(buf) ((uint16_t)(((uint8_t *)(buf))[1] << 8 | ((uint8_t *)(buf))[0]))
#define ZIP_LE_READ32(buf) ((uint32_t)(((uint8_t *)(buf))[3] << 24 | ((uint8_t *)(buf))[2] << 16 | ((uint8_t *)(buf))[1] << 8 | ((uint8_t *)(buf))[0]))
typedef int (*Zip_extract_t)(FILE* zip, FILE* dst, size_t size);

static int Zip_copy(FILE* zip, FILE* dst, size_t size) { // uncompressed?
	uint8_t buffer[ZIP_CHUNK_SIZE];
	while (size) {
		size_t sz = MIN(size, ZIP_CHUNK_SIZE);
		if (sz!= fread(buffer, 1, sz, zip)) return -1;
		if (sz!=fwrite(buffer, 1, sz, dst)) return -1;
		size -= sz;
	}
	return 0;
}
static int Zip_inflate(FILE* zip, FILE* dst, size_t size) { // compressed
	z_stream stream = {0};
	size_t have = 0;
	uint8_t  in[ZIP_CHUNK_SIZE];
	uint8_t out[ZIP_CHUNK_SIZE];
	int ret = -1;

	ret = inflateInit2(&stream, -MAX_WBITS);
	if (ret != Z_OK)
		return ret;
	
	do {
		size_t insize = MIN(size, ZIP_CHUNK_SIZE);

		stream.avail_in = fread(in, 1, insize, zip);
		if (ferror(zip)) {
			(void)inflateEnd(&stream);
			return Z_ERRNO;
		}

		if (!stream.avail_in)
			break;
		stream.next_in = in;

		do {
			stream.avail_out = ZIP_CHUNK_SIZE;
			stream.next_out = out;

			ret = inflate(&stream, Z_NO_FLUSH);
			switch(ret) {
				case Z_NEED_DICT:
					ret = Z_DATA_ERROR;
				case Z_DATA_ERROR:
				case Z_MEM_ERROR:
					(void)inflateEnd(&stream);
					return ret;
			}

			have = ZIP_CHUNK_SIZE - stream.avail_out;
			if (fwrite(out, 1, have, dst) != have || ferror(dst)) {
				(void)inflateEnd(&stream);
				return Z_ERRNO;
			}
		} while (stream.avail_out == 0);

		size -= insize;
	} while (size && ret != Z_STREAM_END);

	(void)inflateEnd(&stream);

	if (!size || ret == Z_STREAM_END) {
		return Z_OK;
	} else {
		return Z_DATA_ERROR;
	}
}

///////////////////////////////////////

static struct Game {
	char path[MAX_PATH];
	char name[MAX_PATH]; // TODO: rename to basename?
	char m3u_path[MAX_PATH];
	char tmp_path[MAX_PATH]; // location of unzipped file
	void* data;
	size_t size;
	int is_open;
} game;
static void Game_open(char* path) {
	LOG_info("Game_open\n");
	memset(&game, 0, sizeof(game));
	
	strcpy((char*)game.path, path);
	strcpy((char*)game.name, strrchr(path, '/')+1);
	
	// if we have a zip file
	if (suffixMatch(".zip", game.path)) {
		LOG_info("is zip file\n");
		int supports_zip = 0;
		int i = 0;
		char* ext;
		char exts[128];
		char* extensions[32];
		strcpy(exts,core.extensions);
		while ((ext=strtok(i?NULL:exts,"|"))) {
			extensions[i++] = ext;
			if (!strcmp("zip", ext)) {
				supports_zip = 1;
				break;
			}
		}
		extensions[i] = NULL;
	
		// if the core doesn't support zip files natively
		if (!supports_zip) {
			FILE *zip = fopen(game.path, "r");
			if (zip==NULL) {
				LOG_error("Error opening archive: %s\n\t%s\n", game.path, strerror(errno));
				return;
			}
			
			// extract a known file format
			uint8_t header[ZIP_HEADER_SIZE];
			uint32_t next = 0;
			uint16_t len = 0;
			char filename[MAX_PATH];
			uint32_t compressed_size = 0;
			char extension[8];
			while (1) {
				if (next) fseek(zip, next, SEEK_CUR);
				
				if (ZIP_HEADER_SIZE!=fread(header, 1, ZIP_HEADER_SIZE, zip)) break;
				
				if ((uint16_t)(header[6]) & 0x0008) break;
				
				len = ZIP_LE_READ16(&header[26]);
				if (len>=MAX_PATH) break;
				
				if (len!=fread(filename,1,len,zip)) break;
				filename[len] = '\0';
				LOG_info("filename: %s\n", filename);
				
				compressed_size = ZIP_LE_READ32(&header[18]);
				
				fseek(zip, ZIP_LE_READ16(&header[28]), SEEK_CUR);
				next = compressed_size;
				
				int found = 0;
				for (i=0; extensions[i]; i++) {
					sprintf(extension, ".%s", extensions[i]);
					if (suffixMatch(extension, filename)) {
						
						found = 1;
						break;
					}
				}
				if (!found) continue;
				
				char tmp_template[MAX_PATH];
				strcpy(tmp_template, "/tmp/minarch-XXXXXX");
				char* tmp_dirname = mkdtemp(tmp_template);
				// LOG_info("tmp_dirname: %s\n", tmp_dirname);
				sprintf(game.tmp_path, "%s/%s", tmp_dirname, basename(filename));
				
				// TODO: we need to clear game.tmp_path if anything below this point fails!
				
				FILE* dst = fopen(game.tmp_path, "w");
				if (dst==NULL) {
					game.tmp_path[0] = '\0';
					LOG_error("Error extracting file: %s\n\t%s\n", filename, strerror(errno));
					return;
				}
				
				Zip_extract_t extract = NULL;
				switch (ZIP_LE_READ16(&header[8])) {
					case 0: extract = Zip_copy; break;
					case 8: extract = Zip_inflate; break;
				}
				
				if (!extract || extract(zip,dst,compressed_size)) {
					game.tmp_path[0] = '\0';
					LOG_error("Error extracting file: %s\n\t%s\n", filename, strerror(errno));
					return;
				}
				
				fclose(dst);
				
				break;
			}
			
			fclose(zip);
		}
	}
		
	// some cores handle opening files themselves, eg. pcsx_rearmed
	// if the frontend tries to load a 500MB file itself bad things happen
	if (!core.need_fullpath) {
		path = game.tmp_path[0]=='\0'?game.path:game.tmp_path;
		
		FILE *file = fopen(path, "r");
		if (file==NULL) {
			LOG_error("Error opening game: %s\n\t%s\n", path, strerror(errno));
			return;
		}
	
		fseek(file, 0, SEEK_END);
		game.size = ftell(file);
	
		rewind(file);
		game.data = malloc(game.size);
		if (game.data==NULL) {
			LOG_error("Couldn't allocate memory for file: %s\n", path);
			return;
		}
	
		fread(game.data, sizeof(uint8_t), game.size, file);
	
		fclose(file);
	}
	
	// m3u-based?
	char* tmp;
	char m3u_path[256];
	char base_path[256];
	char dir_name[256];

	strcpy(m3u_path, game.path);
	tmp = strrchr(m3u_path, '/') + 1;
	tmp[0] = '\0';
	
	strcpy(base_path, m3u_path);
	
	tmp = strrchr(m3u_path, '/');
	tmp[0] = '\0';

	tmp = strrchr(m3u_path, '/');
	strcpy(dir_name, tmp);
	
	tmp = m3u_path + strlen(m3u_path); 
	strcpy(tmp, dir_name);
	
	tmp = m3u_path + strlen(m3u_path);
	strcpy(tmp, ".m3u");
	
	if (exists(m3u_path)) {
		strcpy(game.m3u_path, m3u_path);
		strcpy((char*)game.name, strrchr(m3u_path, '/')+1);
	}
	
	game.is_open = 1;
}
static void Game_close(void) {
	if (game.data) free(game.data);
	if (game.tmp_path[0]) remove(game.tmp_path);
	game.is_open = 0;
	VIB_setStrength(0); // just in case
}

static struct retro_disk_control_ext_callback disk_control_ext;
static void Game_changeDisc(char* path) {
	
	if (exactMatch(game.path, path) || !exists(path)) return;
	
	Game_close();
	Game_open(path);
	
	struct retro_game_info game_info = {};
	game_info.path = game.path;
	game_info.data = game.data;
	game_info.size = game.size;
	
	disk_control_ext.replace_image_index(0, &game_info);
	putFile(CHANGE_DISC_PATH, path); // MinUI still needs to know this to update recents.txt
}

///////////////////////////////////////

static void SRAM_getPath(char* filename) {
	sprintf(filename, "%s/%s.sav", core.saves_dir, game.name);
}
// the save RAM as last read from or written to its file, so pausing doesn't rewrite (and sync) an unchanged save
static uint8_t* sram_last = NULL;
static size_t sram_last_size = 0;
static void SRAM_remember(void* sram, size_t size) {
	uint8_t* copy = realloc(sram_last, size);
	if (!copy) return;
	memcpy(copy, sram, size);
	sram_last = copy;
	sram_last_size = size;
}
static void SRAM_read(void) {
	size_t sram_size = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (!sram_size) return;
	
	char filename[MAX_PATH];
	SRAM_getPath(filename);
	printf("sav path (read): %s\n", filename);
	
	FILE *sram_file = fopen(filename, "r");
	if (!sram_file) return;

	void* sram = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);

	if (!sram || !fread(sram, 1, sram_size, sram_file)) {
		LOG_error("Error reading SRAM data\n");
	}
	else SRAM_remember(sram, sram_size);

	fclose(sram_file);
}
// the card catches up on its own thread: a save is complete in memory once written, and waiting for every pending
// write on the card to land made saving slow (launch.sh syncs again when the game exits)
static void* syncThread(void* arg) {
	sync();
	return NULL;
}
static void syncLater(void) {
	pthread_t thread;
	if (pthread_create(&thread, NULL, syncThread, NULL)==0) pthread_detach(thread);
	else sync();
}
static void SRAM_write(void) {
	size_t sram_size = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (!sram_size) return;
	
	void* current = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
	if (current && sram_last && sram_last_size==sram_size && !memcmp(current, sram_last, sram_size)) return; // unchanged

	char filename[MAX_PATH];
	SRAM_getPath(filename);
	printf("sav path (write): %s\n", filename);
		
	FILE *sram_file = fopen(filename, "w");
	if (!sram_file) {
		LOG_error("Error opening SRAM file: %s\n", strerror(errno));
		return;
	}

	void *sram = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);

	if (!sram || sram_size != fwrite(sram, 1, sram_size, sram_file)) {
		LOG_error("Error writing SRAM data to file\n");
	}
	else SRAM_remember(sram, sram_size);

	fclose(sram_file);

	syncLater();
}

///////////////////////////////////////

static void RTC_getPath(char* filename) {
	sprintf(filename, "%s/%s.rtc", core.saves_dir, game.name);
}
static void RTC_read(void) {
	size_t rtc_size = core.get_memory_size(RETRO_MEMORY_RTC);
	if (!rtc_size) return;
	
	char filename[MAX_PATH];
	RTC_getPath(filename);
	printf("rtc path (read): %s\n", filename);
	
	FILE *rtc_file = fopen(filename, "r");
	if (!rtc_file) return;

	void* rtc = core.get_memory_data(RETRO_MEMORY_RTC);

	if (!rtc || !fread(rtc, 1, rtc_size, rtc_file)) {
		LOG_error("Error reading RTC data\n");
	}

	fclose(rtc_file);
}
static void RTC_write(void) {
	size_t rtc_size = core.get_memory_size(RETRO_MEMORY_RTC);
	if (!rtc_size) return;
	
	char filename[MAX_PATH];
	RTC_getPath(filename);
	printf("rtc path (write) size(%u): %s\n", rtc_size, filename);
		
	FILE *rtc_file = fopen(filename, "w");
	if (!rtc_file) {
		LOG_error("Error opening RTC file: %s\n", strerror(errno));
		return;
	}

	void *rtc = core.get_memory_data(RETRO_MEMORY_RTC);

	if (!rtc || rtc_size != fwrite(rtc, 1, rtc_size, rtc_file)) {
		LOG_error("Error writing RTC data to file\n");
	}

	fclose(rtc_file);

	syncLater(); // (as the save does: the card catches up on its own thread)
}

///////////////////////////////////////

static void Rewind_reset(void);
static int state_slot = 0;
static void State_getPath(char* filename) { // filename is MAX_PATH*2
	snprintf(filename, MAX_PATH*2, "%s/%s.st%i", core.states_dir, game.name, state_slot);
}
static void State_read(void) { // from picoarch
	size_t state_size = core.serialize_size();
	if (!state_size) return;

	int was_ff = fast_forward;
	fast_forward = 0;

	void *state = calloc(1, state_size);
	if (!state) {
		LOG_error("Couldn't allocate memory for state\n");
		goto error;
	}

	char filename[MAX_PATH*2];
	State_getPath(filename);
	
	FILE *state_file = fopen(filename, "r");
	if (!state_file) {
		if (state_slot!=8) { // st8 is a default state in MiniUI and may not exist, that's okay
			LOG_error("Error opening state file: %s (%s)\n", filename, strerror(errno));
		}
		goto error;
	}
	
	// some cores report the wrong serialize size initially for some games, eg. mgba: Wario Land 4
	// so we allow a size mismatch as long as the actual size fits in the buffer we've allocated
	if (state_size < fread(state, 1, state_size, state_file)) {
		LOG_error("Error reading state data from file: %s (%s)\n", filename, strerror(errno));
		goto error;
	}

	if (!core.unserialize(state, state_size)) {
		LOG_error("Error restoring save state: %s (%s)\n", filename, strerror(errno));
		goto error;
	}
	RA_stateLoaded(); // a hardcore session ends here
	Rewind_reset(); // its history belongs to the game before the load

error:
	if (state) free(state);
	if (state_file) fclose(state_file);
	
	fast_forward = was_ff;
}
static void State_write(void) { // from picoarch
	size_t state_size = core.serialize_size();
	if (!state_size) return;
	
	int was_ff = fast_forward;
	fast_forward = 0;

	FILE *state_file = NULL;
	void *state = calloc(1, state_size);
	if (!state) {
		LOG_error("Couldn't allocate memory for state\n");
		goto error;
	}

	char filename[MAX_PATH*2];
	State_getPath(filename);
	
	if (!core.serialize(state, state_size)) {
		LOG_error("Error creating save state: %s (%s)\n", filename, strerror(errno));
		goto error;
	}

	// beside the old save until it's all on the card: losing power mid-write costs this save, not that one too
	char tmp_name[sizeof(filename)+8];
	snprintf(tmp_name, sizeof(tmp_name), "%s.tmp", filename);
	state_file = fopen(tmp_name, "w");
	if (!state_file) {
		LOG_error("Error opening state file: %s (%s)\n", tmp_name, strerror(errno));
		goto error;
	}

	if (state_size != fwrite(state, 1, state_size, state_file) || fflush(state_file) || fsync(fileno(state_file))) {
		LOG_error("Error writing state data to file: %s (%s)\n", tmp_name, strerror(errno));
		fclose(state_file);
		state_file = NULL;
		unlink(tmp_name);
		goto error;
	}
	fclose(state_file);
	state_file = NULL;
	if (rename(tmp_name, filename)) LOG_error("Error replacing state file: %s (%s)\n", filename, strerror(errno));

error:
	if (state) free(state);
	if (state_file) fclose(state_file);

	syncLater();
	
	fast_forward = was_ff;
}
static void State_writeDisc(int slot);
static void State_autosave(void) {
	int last_state_slot = state_slot;
	state_slot = AUTO_RESUME_SLOT;
	State_write();
	state_slot = last_state_slot;
	State_writeDisc(AUTO_RESUME_SLOT); // so resuming a multi-disc game starts the disc this was saved on
}
// in hardcore the resume waits until the game is identified: games with achievements start fresh instead
#define RESUME_WAIT_MS 8000
static int deferred_resume_slot = -1;
static uint32_t deferred_resume_at = 0;
static void State_resumeSlot(int slot) {
	int last_state_slot = state_slot;
	state_slot = slot;
	State_read();
	state_slot = last_state_slot;
}
static void State_resume(void) {
	if (!exists(RESUME_SLOT_PATH)) return;
	
	int slot = getInt(RESUME_SLOT_PATH);
	unlink(RESUME_SLOT_PATH);
	if (RA_HARDCORE_AVAILABLE && exists(RA_HARDCORE_PATH) && RA_isLoading()) {
		deferred_resume_slot = slot;
		deferred_resume_at = SDL_GetTicks();
		return;
	}
	State_resumeSlot(slot);
}
static void State_updateDeferredResume(void) { // once per frame until it's decided
	if (deferred_resume_slot<0) return;
	if (RA_isLoading() && SDL_GetTicks()-deferred_resume_at<RESUME_WAIT_MS) return;
	if (RA_isHardcore()) RA_notify("RetroAchievements  \xC2\xB7  Hardcore", "Started fresh", "Save states would end hardcore, in-game saves still work");
	else State_resumeSlot(deferred_resume_slot);
	deferred_resume_slot = -1;
}

///////////////////////////////

typedef struct Option {
	char* key;
	char* name; // desc
	char* desc; // info, truncated
	char* full; // info, longer but possibly still truncated
	char* var;
	int default_value;
	int value;
	int count; // TODO: drop this?
	int lock;
	char** values;
	char** labels;
} Option;
typedef struct OptionList {
	int count;
	int changed;
	Option* options;
	
	int enabled_count;
	Option** enabled_options;
	// OptionList_callback_t on_set;
} OptionList;

static char* onoff_labels[] = {
	"Off",
	"On",
	NULL
};
static char* scaling_labels[] = {
	"Native",
	"Aspect",
	"Fullscreen",
	"Cropped",
	NULL
};
static char* effect_labels[] = {
	"None",
	"Line",
	"Grid",
	NULL
};
static char* sharpness_labels[] = {
	"Sharp",
	"Crisp",
	"Soft",
	NULL
};
static char* tearing_labels[] = {
	"Off",
	"Lenient",
	"Strict",
	NULL
};
static char* max_ff_labels[] = {
	"None",
	"2x",
	"3x",
	"4x",
	"5x",
	"6x",
	"7x",
	"8x",
	NULL,
};

///////////////////////////////

enum {
	FE_OPT_SCALING,
	FE_OPT_EFFECT,
	FE_OPT_BORDER,
	FE_OPT_SHARPNESS,
	FE_OPT_TEARING,
	FE_OPT_OVERCLOCK,
	FE_OPT_THREAD,
	FE_OPT_DEBUG,
	FE_OPT_MAXFF,
	FE_OPT_RUMBLE, // listed only for the cores that can rumble
	FE_OPT_VERTICAL, // listed only for a game whose core asks for rotation
	FE_OPT_COUNT,
};

enum {
	SHORTCUT_SAVE_STATE,
	SHORTCUT_LOAD_STATE,
	SHORTCUT_RESET_GAME,
	SHORTCUT_SAVE_QUIT,
	SHORTCUT_CYCLE_SCALE,
	SHORTCUT_CYCLE_EFFECT,
	SHORTCUT_TOGGLE_FF,
	SHORTCUT_HOLD_FF,
	SHORTCUT_HOLD_REWIND,
	SHORTCUT_COUNT,
};

#define LOCAL_BUTTON_COUNT 16 // depends on device
#define RETRO_BUTTON_COUNT 16 // allow L3/R3 to be remapped by user if desired, eg. Virtual Boy uses extra buttons for right d-pad

typedef struct ButtonMapping { 
	char* name;
	int retro;
	int local; // TODO: dislike this name...
	int mod;
	int default_;
	int ignore;
} ButtonMapping;

static ButtonMapping default_button_mapping[] = { // used if pak.cfg doesn't exist or doesn't have bindings
	{"Up",			RETRO_DEVICE_ID_JOYPAD_UP,		BTN_ID_DPAD_UP},
	{"Down",		RETRO_DEVICE_ID_JOYPAD_DOWN,	BTN_ID_DPAD_DOWN},
	{"Left",		RETRO_DEVICE_ID_JOYPAD_LEFT,	BTN_ID_DPAD_LEFT},
	{"Right",		RETRO_DEVICE_ID_JOYPAD_RIGHT,	BTN_ID_DPAD_RIGHT},
	{"A Button",	RETRO_DEVICE_ID_JOYPAD_A,		BTN_ID_A},
	{"B Button",	RETRO_DEVICE_ID_JOYPAD_B,		BTN_ID_B},
	{"X Button",	RETRO_DEVICE_ID_JOYPAD_X,		BTN_ID_X},
	{"Y Button",	RETRO_DEVICE_ID_JOYPAD_Y,		BTN_ID_Y},
	{"Start",		RETRO_DEVICE_ID_JOYPAD_START,	BTN_ID_START},
	{"Select",		RETRO_DEVICE_ID_JOYPAD_SELECT,	BTN_ID_SELECT},
	{"L1 Button",	RETRO_DEVICE_ID_JOYPAD_L,		BTN_ID_L1},
	{"R1 Button",	RETRO_DEVICE_ID_JOYPAD_R,		BTN_ID_R1},
	{"L2 Button",	RETRO_DEVICE_ID_JOYPAD_L2,		BTN_ID_L2},
	{"R2 Button",	RETRO_DEVICE_ID_JOYPAD_R2,		BTN_ID_R2},
	{"L3 Button",	RETRO_DEVICE_ID_JOYPAD_L3,		BTN_ID_L3},
	{"R3 Button",	RETRO_DEVICE_ID_JOYPAD_R3,		BTN_ID_R3},
	{NULL,0,0}
};
static ButtonMapping button_label_mapping[] = { // used to lookup the retro_id and local btn_id from button name
	{"NONE",	-1,								BTN_ID_NONE},
	{"UP",		RETRO_DEVICE_ID_JOYPAD_UP,		BTN_ID_DPAD_UP},
	{"DOWN",	RETRO_DEVICE_ID_JOYPAD_DOWN,	BTN_ID_DPAD_DOWN},
	{"LEFT",	RETRO_DEVICE_ID_JOYPAD_LEFT,	BTN_ID_DPAD_LEFT},
	{"RIGHT",	RETRO_DEVICE_ID_JOYPAD_RIGHT,	BTN_ID_DPAD_RIGHT},
	{"A",		RETRO_DEVICE_ID_JOYPAD_A,		BTN_ID_A},
	{"B",		RETRO_DEVICE_ID_JOYPAD_B,		BTN_ID_B},
	{"X",		RETRO_DEVICE_ID_JOYPAD_X,		BTN_ID_X},
	{"Y",		RETRO_DEVICE_ID_JOYPAD_Y,		BTN_ID_Y},
	{"START",	RETRO_DEVICE_ID_JOYPAD_START,	BTN_ID_START},
	{"SELECT",	RETRO_DEVICE_ID_JOYPAD_SELECT,	BTN_ID_SELECT},
	{"L1",		RETRO_DEVICE_ID_JOYPAD_L,		BTN_ID_L1},
	{"R1",		RETRO_DEVICE_ID_JOYPAD_R,		BTN_ID_R1},
	{"L2",		RETRO_DEVICE_ID_JOYPAD_L2,		BTN_ID_L2},
	{"R2",		RETRO_DEVICE_ID_JOYPAD_R2,		BTN_ID_R2},
	{"L3",		RETRO_DEVICE_ID_JOYPAD_L3,		BTN_ID_L3},
	{"R3",		RETRO_DEVICE_ID_JOYPAD_R3,		BTN_ID_R3},
	{NULL,0,0}
};
static ButtonMapping core_button_mapping[RETRO_BUTTON_COUNT+1] = {0};

static const char* device_button_names[LOCAL_BUTTON_COUNT] = {
	[BTN_ID_DPAD_UP]	= "UP",
	[BTN_ID_DPAD_DOWN]	= "DOWN",
	[BTN_ID_DPAD_LEFT]	= "LEFT",
	[BTN_ID_DPAD_RIGHT]	= "RIGHT",
	[BTN_ID_SELECT]		= "SELECT",
	[BTN_ID_START]		= "START",
	[BTN_ID_Y]			= "Y",
	[BTN_ID_X]			= "X",
	[BTN_ID_B]			= "B",
	[BTN_ID_A]			= "A",
	[BTN_ID_L1]			= "L1",
	[BTN_ID_R1]			= "R1",
	[BTN_ID_L2]			= "L2",
	[BTN_ID_R2]			= "R2",
	[BTN_ID_L3]			= "L3",
	[BTN_ID_R3]			= "R3",
};


// NOTE: these must be in BTN_ID_ order also off by 1 because of NONE (which is -1 in BTN_ID_ land)
static char* button_labels[] = {
	"NONE", // displayed by default
	"UP",
	"DOWN",
	"LEFT",
	"RIGHT",
	"A",
	"B",
	"X",
	"Y",
	"START",
	"SELECT",
	"L1",
	"R1",
	"L2",
	"R2",
	"L3",
	"R3",
	"MENU+UP",
	"MENU+DOWN",
	"MENU+LEFT",
	"MENU+RIGHT",
	"MENU+A",
	"MENU+B",
	"MENU+X",
	"MENU+Y",
	"MENU+START",
	"MENU+SELECT",
	"MENU+L1",
	"MENU+R1",
	"MENU+L2",
	"MENU+R2",
	"MENU+L3",
	"MENU+R3",
	NULL,
};
static char* overclock_labels[] = {
	"Powersave",
	"Normal",
	"Performance",
	"Auto",
	NULL,
};
#define OVERCLOCK_AUTO 3

// TODO: this should be provided by the core
static char* gamepad_labels[] = {
	"Standard",
	"DualShock",
	NULL,
};
static char* gamepad_values[] = {
	"1",
	"517",
	NULL,
};

enum {
	CONFIG_NONE,
	CONFIG_CONSOLE,
	CONFIG_GAME,
};

static inline char* getScreenScalingDesc(void) {
	if (GFX_supportsOverscan()) {
		return "Native uses integer scaling. Aspect uses core\nreported aspect ratio. Fullscreen has non-square\npixels. Cropped is integer scaled then cropped.";
	}
	else {
		return "Native uses integer scaling.\nAspect uses core reported aspect ratio.\nFullscreen has non-square pixels.";
	}
}
static inline int getScreenScalingCount(void) {
	return GFX_supportsOverscan() ? 4 : 3;
}
	

static struct Config {
	char* system_cfg; // system.cfg based on system limitations
	char* default_cfg; // pak.cfg based on platform limitations
	char* user_cfg; // minarch.cfg or game.cfg based on user preference
	char* device_tag;
	OptionList frontend;
	OptionList core;
	ButtonMapping* controls;
	ButtonMapping* shortcuts;
	int loaded;
	int initialized;
} config = {
	.frontend = { // (OptionList)
		.count = FE_OPT_COUNT,
		.options = (Option[]){
			[FE_OPT_SCALING] = {
				.key	= "minarch_screen_scaling", 
				.name	= "Screen Scaling",
				.desc	= NULL, // will call getScreenScalingDesc()
				.default_value = 1,
				.value = 1,
				.count = 3, // will call getScreenScalingCount()
				.values = scaling_labels,
				.labels = scaling_labels,
			},
			[FE_OPT_EFFECT] = {
				.key	= "minarch_screen_effect",
				.name	= "Screen Effect",
				.desc	= "Grid simulates an LCD grid.\nLine simulates CRT scanlines.\nEffects usually look best at native scaling.",
				.default_value = 0,
				.value = 0,
				.count = 3,
				.values = effect_labels,
				.labels = effect_labels,
			},
			[FE_OPT_BORDER] = {
				.key	= "minarch_screen_border",
				.name	= "Screen Bezel",
				.desc	= "Fills the black bars around the game\nwith an image from /Bezels.\nThe game itself is never resized.",
				.default_value = 0,
				.value = 0,
				.count = 2,
				.values = onoff_labels,
				.labels = onoff_labels,
			},
			[FE_OPT_SHARPNESS] = {
				.key	= "minarch_screen_sharpness",
				.name	= "Screen Sharpness",
				.desc	= "Sharp uses nearest neighbor sampling.\nCrisp integer upscales before linear sampling.\nSoft uses linear sampling.",
				.default_value = 2,
				.value = 2,
				.count = 3,
				.values = sharpness_labels,
				.labels = sharpness_labels,
			},
			[FE_OPT_TEARING] = {
				.key	= "minarch_prevent_tearing",
				.name	= "Prevent Tearing",
				.desc	= "Wait for vsync before drawing the next frame.\nLenient only waits when within frame budget.\nStrict always waits.",
				.default_value = VSYNC_LENIENT,
				.value = VSYNC_LENIENT,
				.count = 3,
				.values = tearing_labels,
				.labels = tearing_labels,
			},
			[FE_OPT_OVERCLOCK] = {
				.key	= "minarch_cpu_speed",
				.name	= "CPU Speed",
				.desc	= "Auto uses the lowest speed that keeps the game\nat full speed (up to Normal), which saves battery.\nPerformance is faster, but can freeze some games.",
				.default_value = OVERCLOCK_AUTO,
				.value = OVERCLOCK_AUTO,
				.count = 4,
				.values = overclock_labels,
				.labels = overclock_labels,
			},
			[FE_OPT_THREAD] = {
				.key	= "minarch_thread_video",
				.name	= "Prioritize Audio",
				.desc	= "Can eliminate crackle but\nmay cause dropped frames.\nOnly turn on if necessary.",
				.default_value = 0,
				.value = 0,
				.count = 2,
				.values = onoff_labels,
				.labels = onoff_labels,
			},
			[FE_OPT_DEBUG] = {
				.key	= "minarch_debug_hud",
				.name	= "Debug HUD",
				.desc	= "Show frames per second, cpu load,\nresolution, and scaler information.",
				.default_value = 0,
				.value = 0,
				.count = 2,
				.values = onoff_labels,
				.labels = onoff_labels,
			},
			[FE_OPT_MAXFF] = {
				.key	= "minarch_max_ff_speed",
				.name	= "Max FF Speed",
				.desc	= "Fast forward will not exceed the\nselected speed (but may be less\ndepending on game and emulator).",
				.default_value = 3, // 4x
				.value = 3, // 4x
				.count = 8,
				.values = max_ff_labels,
				.labels = max_ff_labels,
			},
			[FE_OPT_RUMBLE] = {
				.key	= "minarch_rumble_strength",
				.name	= "Rumble Strength",
				.desc	= "How strongly games that\nsupport rumble vibrate.",
				.default_value = 7,
				.value = 7,
				.count = 11,
				.values = rumble_level_labels,
				.labels = rumble_level_labels,
			},
			[FE_OPT_VERTICAL] = {
				.key	= "minarch_vertical_games",
				.name	= "Vertical Games",
				.desc	= "Upright shows a vertical game the right\nway up, in the middle of the screen.\nSideways fills the screen: turn the A30.",
				.default_value = VERTICAL_UPRIGHT,
				.value = VERTICAL_UPRIGHT,
				.count = 2,
				.values = vertical_labels,
				.labels = vertical_labels,
			},
			[FE_OPT_COUNT] = {NULL}
		}
	},
	.core = { // (OptionList)
		.count = 0,
		.options = (Option[]){
			{NULL},
		},
	},
	.controls = default_button_mapping,
	.shortcuts = (ButtonMapping[]){
		[SHORTCUT_SAVE_STATE]			= {"Save State",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_LOAD_STATE]			= {"Load State",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_RESET_GAME]			= {"Reset Game",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_SAVE_QUIT]			= {"Save & Quit",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_CYCLE_SCALE]			= {"Cycle Scaling",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_CYCLE_EFFECT]			= {"Cycle Effect",		-1, BTN_ID_NONE, 0},
		[SHORTCUT_TOGGLE_FF]			= {"Toggle FF",			-1, BTN_ID_NONE, 0},
		[SHORTCUT_HOLD_FF]				= {"Hold FF",			-1, BTN_ID_NONE, 0},
		[SHORTCUT_HOLD_REWIND]			= {"Hold Rewind",		-1, BTN_ID_NONE, 0},
		{NULL}
	},
};
static int Config_getValue(char* cfg, const char* key, char* out_value, int* lock) { // gets value from string
	char* tmp = cfg;
	while ((tmp = strstr(tmp, key))) {
		if (lock!=NULL && tmp>cfg && *(tmp-1)=='-') *lock = 1; // prefixed with a `-` means lock
		tmp += strlen(key);
		if (!strncmp(tmp, " = ", 3)) break; // matched
	};
	if (!tmp) return 0;
	tmp += 3;
	
	strncpy(out_value, tmp, 256);
	out_value[256 - 1] = '\0';
	tmp = strchr(out_value, '\n');
	if (!tmp) tmp = strchr(out_value, '\r');
	if (tmp) *tmp = '\0';

	// LOG_info("\t%s = %s (%s)\n", key, out_value, (lock && *lock) ? "hidden":"shown");
	return 1;
}

// Auto CPU speed: the lowest clock that keeps the game at full speed, found by watching how much of each frame's
// time goes to emulating it (not to waiting on the screen or the audio). It starts where Normal is and steps down while
// a notch lower would still leave plenty of room, and goes back up the moment a frame gets close to running late
static const int auto_mhz[] = { 480, 648, 816, 1008, 1200, 1344, 1512 };
#define AUTO_LEVELS (int)(sizeof(auto_mhz) / sizeof(auto_mhz[0]))
#define AUTO_START 5 // 1344, Normal's
#define AUTO_WINDOW 60 // frames averaged
#define AUTO_SETTLE 20 // frames ignored after a change, while it takes hold
#define AUTO_CALM_WINDOWS 3 // windows in a row with room to spare before stepping down
#define AUTO_CALM_MAX 40 // (when lower notches keep failing: about 40 seconds between tries)
#define AUTO_HOLD_WINDOWS 30 // a notch that's held this long (about 30 seconds) is settled
static int auto_level = AUTO_START;
// a GPU core (N64): when the sound's running low, the next frame isn't drawn, which lets the machine catch up. A frame
// missed is much less noticeable than the sound breaking up
#define HW_SOUND_FRAMES 8 // the ring: it has to ride out slow frames, at 133ms of latency when it's full
#define HW_SOUND_LOW 5 // below this many frames of sound, it skips
#define HW_SKIP_MOST 2 // in a row
#define HW_SOUND_DRY 2 // this few, it skips whatever else it's been doing
#define HW_CAUGHT_UP 6 // frames since it last had to wait for room in the ring: games send sound in lumps, not every frame, so the ring dips even with time to spare
static uint64_t hw_wait_seen = 0;
static int hw_since_wait = 0;
static uint64_t hw_worst_us = 0; // the longest frame's work, sound's wait left out
static int hw_late = 0; // frames that took the time of two
static int hw_skip = 0;
static int hw_skip_row = 0;
static int hw_skipped = 0;
static int hw_frames = 0;
static uint64_t hw_run_us = 0;
static uint64_t hw_flip_us = 0;
static uint64_t hw_waited = 0;
static int hw_direct = 0; // frames that went straight to the screen
static int hw_need_pixels = 0;
static unsigned hw_frame_w = 0;
static unsigned hw_frame_h = 0;
static void HW_beforeFrame(void) {
	if (!HW_active()) return;
	uint64_t waited = SND_waitedUs();
	hw_since_wait = waited!=hw_wait_seen ? 0 : hw_since_wait + 1;
	hw_wait_seen = waited;
	int queued = SND_queuedFrames();
	int behind = queued<HW_SOUND_DRY || (queued<HW_SOUND_LOW && hw_since_wait>=HW_CAUGHT_UP);
	hw_skip = !fast_forward && hw_skip_row<HW_SKIP_MOST && behind;
	hw_skip_row = hw_skip ? hw_skip_row + 1 : 0;
	hw_skipped += hw_skip;
}
static void HW_afterFrame(uint64_t frame_us) {
	if (!HW_active()) return;
	hw_run_us += frame_us;
	uint64_t waited = SND_waitedUs();
	uint64_t frame_wait = waited - hw_wait_seen;
	uint64_t work = frame_us>frame_wait ? frame_us - frame_wait : 0;
	if (work>hw_worst_us) hw_worst_us = work;
	hw_late += work>33333;
	if (++hw_frames<600) return; // every 10 seconds or so, how it's going
	LOG_info("hw: %i frames, each %ius: idle %ius, read back %ius, on screen %ius, worst %ius, %i late; %i drawn straight, %i skipped, sound ran dry %i times, %i frames of it queued\n", hw_frames, (int)(hw_run_us/hw_frames), (int)((waited-hw_waited)/hw_frames), (int)(HW_takeReadUs()/hw_frames), (int)(hw_flip_us/hw_frames), (int)hw_worst_us, hw_late, hw_direct, hw_skipped, SND_takeUnderruns(), SND_queuedFrames());
	hw_waited = waited;
	hw_direct = 0;
	hw_frames = hw_skipped = hw_late = 0;
	hw_run_us = hw_flip_us = hw_worst_us = 0;
}

static int auto_settle = 120; // the first two seconds of a game (loading, achievements signing in) say nothing
static int auto_frames = 0;
static int auto_calm = 0;
static int auto_calm_needed = AUTO_CALM_WINDOWS; // grows each time a lower notch doesn't hold, so it isn't retried every few seconds
static int auto_stable = 0; // windows since the last change
static int auto_close = 0; // frames in a row close to running late
static int auto_floor = 0; // a notch where a frame ran late isn't gone back to this session
static uint64_t auto_sum = 0;
static uint64_t auto_peak = 0;
static uint64_t auto_flip_us = 0; // in GFX_flip this frame (mostly waiting for the screen)
// the A30 changes speed by writing the CPU clock straight to the PLL, at the voltage it booted with: 1512MHz is past
// what that holds for long, and freezes games (seen in mGBA and Snes9x). Auto stops at Normal's 1344 there, and only
// picking Performance goes higher
static int Auto_maxLevel(void) {
	return !strcmp(PLATFORM, "my282") ? AUTO_START : AUTO_LEVELS-1;
}
static void Auto_set(int level, char* why) {
	level = MIN(level, Auto_maxLevel());
	if (level>auto_level && auto_stable<AUTO_HOLD_WINDOWS && strcmp(why, "fast forward")) auto_calm_needed = MIN(auto_calm_needed * 2, AUTO_CALM_MAX); // that notch didn't hold
	auto_stable = 0;
	auto_close = 0;
	auto_level = level;
	auto_settle = AUTO_SETTLE;
	auto_frames = auto_calm = 0;
	auto_sum = auto_peak = 0;
	PWR_setCPUFreq(auto_mhz[level]);
	LOG_info("cpu: %iMHz (%s)\n", auto_mhz[level], why);
}
// a game's floor is kept beside its settings, so next time it starts there instead of finding it with a stutter
static void Auto_floorPath(char* path) {
	snprintf(path, MAX_PATH, "%s/%s.cpu", core.config_dir, game.name);
}
static void Auto_load(void) {
	char path[MAX_PATH];
	Auto_floorPath(path);
	if (!exists(path)) return;
	int mhz = getInt(path);
	for (int i=0; i<AUTO_LEVELS; i++) if (auto_mhz[i]==mhz) auto_floor = i;
	auto_floor = MIN(auto_floor, Auto_maxLevel());
	if (auto_floor>auto_level) auto_level = auto_floor;
	auto_level = MIN(auto_level, Auto_maxLevel());
	LOG_info("cpu: saved AUTO history %iMHz, limited AUTO start %iMHz (mode %i)\n", mhz, auto_mhz[auto_level], overclock);
}
static void Auto_remember(void) {
	char path[MAX_PATH];
	Auto_floorPath(path);
	putInt(path, auto_mhz[auto_floor]);
}
static void Auto_reset(void) { // a frame or two after a menu or a load runs long and means nothing
	auto_settle = MAX(auto_settle, AUTO_SETTLE); // (keeps a game's first two seconds)
	auto_frames = auto_calm = 0;
	auto_sum = auto_peak = 0;
	SND_takeWaitUs();
	auto_flip_us = 0;
}
static void Auto_frame(uint64_t frame_us) {
	uint64_t waited = SND_takeWaitUs() + auto_flip_us;
	auto_flip_us = 0;
	if (overclock!=OVERCLOCK_AUTO) return;
	if (fast_forward) { // as fast as it goes, back down after
		if (auto_level!=Auto_maxLevel()) Auto_set(Auto_maxLevel(), "fast forward");
		auto_settle = AUTO_SETTLE;
		return;
	}
	if (auto_settle>0) {
		auto_settle -= 1;
		return;
	}
	uint64_t budget = core.fps>0 ? 1000000 / core.fps : 16667;
	if (frame_us>budget*4) { // eg. asleep, or a save, in the middle of the frame: says nothing about the game
		Auto_reset();
		return;
	}
	uint64_t work = frame_us>waited ? frame_us - waited : 0;
	// up now when a frame ran late, or two in a row came close (one alone is often a load or a blip)
	auto_close = work>budget*85/100 ? auto_close + 1 : 0;
	if ((work>budget || auto_close>=2) && auto_level<Auto_maxLevel()) {
		if (work>budget && auto_floor<auto_level+1) { // it stuttered there: not again, this time or next
			auto_floor = auto_level + 1;
			Auto_remember();
		}
		Auto_set(auto_level+1, work>budget ? "late frame" : "busy frames");
		return;
	}
	auto_sum += work;
	if (work>auto_peak) auto_peak = work;
	if (++auto_frames<AUTO_WINDOW) return;
	uint64_t average = auto_sum / auto_frames;
	if (++auto_stable>=AUTO_HOLD_WINDOWS) auto_calm_needed = AUTO_CALM_WINDOWS; // it's held a while: back to trying sooner
	// what a notch lower would take: the work grows as the clock drops (both cores stay on at every speed)
	uint64_t scale = auto_level>0 ? 100 * auto_mhz[auto_level] / auto_mhz[auto_level-1] : 100;
	uint64_t lower_average = average * scale / 100;
	uint64_t lower_peak = auto_peak * scale / 100;
	if (average>budget*60/100 && auto_level<Auto_maxLevel()) Auto_set(auto_level+1, "busy");
	else if (auto_level>auto_floor && lower_average<budget*50/100 && lower_peak<budget*70/100) { // still comfortably under the step up
		if (++auto_calm>=auto_calm_needed) Auto_set(auto_level-1, "room to spare");
		else auto_frames = 0, auto_sum = auto_peak = 0;
	}
	else {
		auto_calm = 0;
		auto_frames = 0;
		auto_sum = auto_peak = 0;
	}
}

static void setOverclock(int i) {
	overclock = i;
	switch (i) {
		case 0: PWR_setCPUSpeed(CPU_SPEED_POWERSAVE); break;
		case 1: PWR_setCPUSpeed(CPU_SPEED_NORMAL); break;
		case 2: PWR_setCPUSpeed(CPU_SPEED_PERFORMANCE); break;
		case OVERCLOCK_AUTO:
			auto_level = MIN(auto_level, Auto_maxLevel());
			PWR_setCPUFreq(auto_mhz[auto_level]); // where it had got to (Normal's at first)
			Auto_reset();
			break;
	}
}
static void setBorder(int enabled) {
	// a per-game bezel (Bezels/<TAG>/<rom>.png) wins over the system one (Bezels/<TAG>.png)
	char path[MAX_PATH] = {0};
	if (enabled) {
		sprintf(path, "%s/%s/%s.png", BEZELS_PATH, core.tag, game.name);
		if (!exists(path)) sprintf(path, "%s/%s.png", BEZELS_PATH, core.tag);
		if (!exists(path)) path[0] = '\0';
	}
	GFX_setBorder(path[0] ? path : NULL);
}
static int toggle_thread = 0;
static void Config_syncFrontend(char* key, int value) {
	int i = -1;
	if (exactMatch(key,config.frontend.options[FE_OPT_SCALING].key)) {
		screen_scaling 	= value;
		
		if (screen_scaling==SCALE_NATIVE) GFX_setSharpness(SHARPNESS_SHARP);
		else GFX_setSharpness(screen_sharpness);
		
		renderer.dst_p = 0;
		i = FE_OPT_SCALING;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_EFFECT].key)) {
		screen_effect = value;
		GFX_setEffect(value);
		renderer.dst_p = 0;
		i = FE_OPT_EFFECT;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_BORDER].key)) {
		screen_border = value;
		setBorder(value);
		i = FE_OPT_BORDER;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_SHARPNESS].key)) {
		screen_sharpness = value;
		
		if (screen_scaling==SCALE_NATIVE) GFX_setSharpness(SHARPNESS_SHARP);
		else GFX_setSharpness(screen_sharpness);

		renderer.dst_p = 0;
		i = FE_OPT_SHARPNESS;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_TEARING].key)) {
		prevent_tearing = value;
		i = FE_OPT_TEARING;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_THREAD].key)) {
		if (HW_active()) value = 0; // a GPU core draws on its own thread's context: never threaded
		int old_value = thread_video || was_threaded;
		toggle_thread = old_value!=value;
		i = FE_OPT_THREAD;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_OVERCLOCK].key)) {
		overclock = value;
		i = FE_OPT_OVERCLOCK;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_DEBUG].key)) {
		show_debug = value;
		i = FE_OPT_DEBUG;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_MAXFF].key)) {
		max_ff_speed = value;
		i = FE_OPT_MAXFF;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_RUMBLE].key)) {
		rumble_level = value;
		i = FE_OPT_RUMBLE;
	}
	else if (exactMatch(key,config.frontend.options[FE_OPT_VERTICAL].key)) {
		vertical_games = value;
		renderer.dst_p = 0; // laid out again for the new shape
		i = FE_OPT_VERTICAL;
	}
	if (i==-1) return;
	Option* option = &config.frontend.options[i];
	option->value = value;
}
static void OptionList_setOptionValue(OptionList* list, const char* key, const char* value);
enum {
	CONFIG_WRITE_ALL,
	CONFIG_WRITE_GAME,
};
static void Config_getPath(char* filename, int override) {
	char device_tag[64] = {0};
	if (config.device_tag) sprintf(device_tag,"-%s",config.device_tag);
	if (override) sprintf(filename, "%s/%s%s.cfg", core.config_dir, game.name, device_tag);
	else sprintf(filename, "%s/minarch%s.cfg", core.config_dir, device_tag);
	LOG_info("Config_getPath %s\n", filename);
}
static void Config_init(void) {
	if (!config.default_cfg || config.initialized) return;
	
	LOG_info("Config_init\n");
	char* tmp = config.default_cfg;
	char* tmp2;
	char* key;
	
	char button_name[128];
	char button_id[128];
	int i = 0;
	while ((tmp = strstr(tmp, "bind "))) {
		tmp += 5; // tmp now points to the button name (plus the rest of the line)
		key = tmp;
		tmp = strstr(tmp, " = ");
		if (!tmp) break;
		
		int len = tmp-key;
		strncpy(button_name, key, len);
		button_name[len] = '\0';
		
		tmp += 3;
		strncpy(button_id, tmp, 128);
		tmp2 = strchr(button_id, '\n');
		if (!tmp2) tmp2 = strchr(button_id, '\r');
		if (tmp2) *tmp2 = '\0';
		
		int retro_id = -1;
		int local_id = -1;
		
		tmp2 = strrchr(button_id, ':');
		int remap = 0;
		if (tmp2) {
			for (int j=0; button_label_mapping[j].name; j++) {
				ButtonMapping* button = &button_label_mapping[j];
				if (!strcmp(tmp2+1,button->name)) {
					retro_id = button->retro;
					break;
				}
			}
			*tmp2 = '\0';
		}
		for (int j=0; button_label_mapping[j].name; j++) {
			ButtonMapping* button = &button_label_mapping[j];
			if (!strcmp(button_id,button->name)) {
				local_id = button->local;
				if (retro_id==-1) retro_id = button->retro;
				break;
			}
		}
		
		tmp += strlen(button_id); // prepare to continue search
		
		LOG_info("\tbind %s (%s) %i:%i\n", button_name, button_id, local_id, retro_id);
		
		// TODO: test this without a final line return
		tmp2 = calloc(strlen(button_name)+1, sizeof(char));
		strcpy(tmp2, button_name);
		ButtonMapping* button = &core_button_mapping[i++];
		button->name = tmp2;
		button->retro = retro_id;
		button->local = local_id;
	};
	
	config.initialized = 1;
}
static void Config_quit(void) {
	if (!config.initialized) return;
	for (int i=0; core_button_mapping[i].name; i++) {
		free(core_button_mapping[i].name);
	}
}
static void Config_readOptionsString(char* cfg) {
	if (!cfg) return;

	LOG_info("Config_readOptions\n");
	char key[256];
	char value[256];
	for (int i=0; config.frontend.options[i].key; i++) {
		Option* option = &config.frontend.options[i];
		if (!Config_getValue(cfg, option->key, value, &option->lock)) continue;
		OptionList_setOptionValue(&config.frontend, option->key, value);
		Config_syncFrontend(option->key, option->value);
	}
	
	if (has_custom_controllers && Config_getValue(cfg,"minarch_gamepad_type",value,NULL)) {
		gamepad_type = strtol(value, NULL, 0);
		int device = strtol(gamepad_values[gamepad_type], NULL, 0);
		core.set_controller_port_device(0, device);
	}
	
	for (int i=0; config.core.options[i].key; i++) {
		Option* option = &config.core.options[i];
		if (!Config_getValue(cfg, option->key, value, &option->lock)) continue;
		OptionList_setOptionValue(&config.core, option->key, value);
	}
}
static void Config_readControlsString(char* cfg) {
	if (!cfg) return;

	LOG_info("Config_readControlsString\n");
	
	char key[256];
	char value[256];
	char* tmp;
	for (int i=0; config.controls[i].name; i++) {
		ButtonMapping* mapping = &config.controls[i];
		sprintf(key, "bind %s", mapping->name);
		sprintf(value, "NONE");
		
		if (!Config_getValue(cfg, key, value, NULL)) continue;
		if ((tmp = strrchr(value, ':'))) *tmp = '\0'; // this is a binding artifact in default.cfg, ignore
		
		int id = -1;
		for (int j=0; button_labels[j]; j++) {
			if (!strcmp(button_labels[j],value)) {
				id = j - 1;
				break;
			}
		}
		// LOG_info("\t%s (%i)\n", value, id);
		
		int mod = 0;
		if (id>=LOCAL_BUTTON_COUNT) {
			id -= LOCAL_BUTTON_COUNT;
			mod = 1;
		}
		
		mapping->local = id;
		mapping->mod = mod;
	}
	
	for (int i=0; config.shortcuts[i].name; i++) {
		ButtonMapping* mapping = &config.shortcuts[i];
		sprintf(key, "bind %s", mapping->name);
		sprintf(value, "NONE");

		if (!Config_getValue(cfg, key, value, NULL)) continue;
		
		int id = -1;
		for (int j=0; button_labels[j]; j++) {
			if (!strcmp(button_labels[j],value)) {
				id = j - 1;
				break;
			}
		}
		
		int mod = 0;
		if (id>=LOCAL_BUTTON_COUNT) {
			id -= LOCAL_BUTTON_COUNT;
			mod = 1;
		}
		// LOG_info("shortcut %s:%s (%i:%i)\n", key,value, id, mod);

		mapping->local = id;
		mapping->mod = mod;
	}
}
static void Config_load(void) {
	LOG_info("Config_load\n");
	
	config.device_tag = getenv("DEVICE");
	LOG_info("config.device_tag %s\n", config.device_tag);
	
	// update for crop overscan support
	Option* scaling_option = &config.frontend.options[FE_OPT_SCALING];
	scaling_option->desc = getScreenScalingDesc();
	scaling_option->count = getScreenScalingCount();
	if (!GFX_supportsOverscan()) {
		scaling_labels[3] = NULL;
	}
	if (!GFX_supportsBorder()) {
		config.frontend.options[FE_OPT_BORDER].lock = 1; // hidden
	}
	if (!core_rotation) config.frontend.options[FE_OPT_VERTICAL].lock = 1; // hidden: only vertical games have it
	if (!VIB_coreHasRumble((char*)core.name)) config.frontend.options[FE_OPT_RUMBLE].lock = 1; // hidden
	
	char* system_path = SYSTEM_PATH "/system.cfg";
	
	char device_system_path[MAX_PATH] = {0};
	if (config.device_tag) sprintf(device_system_path, SYSTEM_PATH "/system-%s.cfg", config.device_tag);
	
	if (config.device_tag && exists(device_system_path)) {
		LOG_info("usng device_system_path: %s\n", device_system_path);
		config.system_cfg = allocFile(device_system_path);
	}
	else if (exists(system_path)) config.system_cfg = allocFile(system_path);
	else config.system_cfg = NULL;
	
	// LOG_info("config.system_cfg: %s\n", config.system_cfg);
	
	char default_path[MAX_PATH];
	getEmuPath((char *)core.tag, default_path);
	char* tmp = strrchr(default_path, '/');
	strcpy(tmp,"/default.cfg");

	char device_default_path[MAX_PATH] = {0};
	if (config.device_tag) {
		getEmuPath((char *)core.tag, device_default_path);
		tmp = strrchr(device_default_path, '/');
		char filename[64];
		sprintf(filename,"/default-%s.cfg", config.device_tag);
		strcpy(tmp,filename);
	}
	
	if (config.device_tag && exists(device_default_path)) {
		LOG_info("usng device_default_path: %s\n", device_default_path);
		config.default_cfg = allocFile(device_default_path);
	}
	else if (exists(default_path)) config.default_cfg = allocFile(default_path);
	else config.default_cfg = NULL;
	
	// LOG_info("config.default_cfg: %s\n", config.default_cfg);
	
	char path[MAX_PATH];
	config.loaded = CONFIG_NONE;
	int override = 0;
	Config_getPath(path, CONFIG_WRITE_GAME);
	if (exists(path)) override = 1; 
	if (!override) Config_getPath(path, CONFIG_WRITE_ALL);
	
	config.user_cfg = allocFile(path);
	if (!config.user_cfg) return;
	
	LOG_info("using user config: %s\n", path);
	
	config.loaded = override ? CONFIG_GAME : CONFIG_CONSOLE;
}
static void Config_free(void) {
	if (config.system_cfg) free(config.system_cfg);
	if (config.default_cfg) free(config.default_cfg);
	if (config.user_cfg) free(config.user_cfg);
}
static void Config_readOptions(void) {
	Config_readOptionsString(config.system_cfg);
	Config_readOptionsString(config.default_cfg);
	Config_readOptionsString(config.user_cfg);

	// screen_scaling = SCALE_NATIVE; // TODO: tmp
}
static void Config_readControls(void) {
	Config_readControlsString(config.default_cfg);
	Config_readControlsString(config.user_cfg);
}
static void Config_write(int override) {
	char path[MAX_PATH];
	// sprintf(path, "%s/%s.cfg", core.config_dir, game.name);
	Config_getPath(path, CONFIG_WRITE_GAME);
	
	if (!override) {
		if (config.loaded==CONFIG_GAME) unlink(path);
		Config_getPath(path, CONFIG_WRITE_ALL);
	}
	config.loaded = override ? CONFIG_GAME : CONFIG_CONSOLE;
	
	FILE *file = fopen(path, "wb");
	if (!file) return;
	
	for (int i=0; config.frontend.options[i].key; i++) {
		Option* option = &config.frontend.options[i];
		fprintf(file, "%s = %s\n", option->key, option->values[option->value]);
	}
	for (int i=0; config.core.options[i].key; i++) {
		Option* option = &config.core.options[i];
		fprintf(file, "%s = %s\n", option->key, option->values[option->value]);
	}
	
	if (has_custom_controllers) fprintf(file, "%s = %i\n", "minarch_gamepad_type", gamepad_type);
	
	for (int i=0; config.controls[i].name; i++) {
		ButtonMapping* mapping = &config.controls[i];
		int j = mapping->local + 1;
		if (mapping->mod) j += LOCAL_BUTTON_COUNT;
		fprintf(file, "bind %s = %s\n", mapping->name, button_labels[j]);
	}
	for (int i=0; config.shortcuts[i].name; i++) {
		ButtonMapping* mapping = &config.shortcuts[i];
		int j = mapping->local + 1;
		if (mapping->mod) j += LOCAL_BUTTON_COUNT;
		fprintf(file, "bind %s = %s\n", mapping->name, button_labels[j]);
	}
	
	fclose(file);
	sync();
}
static void Config_restore(void) {
	char path[MAX_PATH];
	if (config.loaded==CONFIG_GAME) {
		if (config.device_tag) sprintf(path, "%s/%s-%s.cfg", core.config_dir, game.name, config.device_tag);
		else sprintf(path, "%s/%s.cfg", core.config_dir, game.name);
		unlink(path);
		LOG_info("deleted game config: %s\n", path);
	}
	else if (config.loaded==CONFIG_CONSOLE) {
		if (config.device_tag) sprintf(path, "%s/minarch-%s.cfg", core.config_dir, config.device_tag);
		else sprintf(path, "%s/minarch.cfg", core.config_dir);
		unlink(path);
		LOG_info("deleted console config: %s\n", path);
	}
	config.loaded = CONFIG_NONE;
	
	for (int i=0; config.frontend.options[i].key; i++) {
		Option* option = &config.frontend.options[i];
		option->value = option->default_value;
		Config_syncFrontend(option->key, option->value);
	}
	for (int i=0; config.core.options[i].key; i++) {
		Option* option = &config.core.options[i];
		option->value = option->default_value;
	}
	config.core.changed = 1; // let the core know
	
	if (has_custom_controllers) {
		gamepad_type = 0;
		core.set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
	}

	for (int i=0; config.controls[i].name; i++) {
		ButtonMapping* mapping = &config.controls[i];
		mapping->local = mapping->default_;
		mapping->mod = 0;
	}
	for (int i=0; config.shortcuts[i].name; i++) {
		ButtonMapping* mapping = &config.shortcuts[i];
		mapping->local = BTN_ID_NONE;
		mapping->mod = 0;
	}
	
	Config_load();
	Config_readOptions();
	Config_readControls();
	Config_free();
	
	renderer.dst_p = 0;
}

///////////////////////////////
static struct Special {
	int palette_updated;
} special;
static void Special_updatedDMGPalette(int frames) {
	// LOG_info("Special_updatedDMGPalette(%i)\n", frames);
	special.palette_updated = frames; // must wait a few frames
}
static void Special_refreshDMGPalette(void) {
	special.palette_updated -= 1;
	if (special.palette_updated>0) return;
	
	int rgb = getInt("/tmp/dmg_grid_color");
	GFX_setEffectColor(rgb);
}
static void Special_init(void) {
	if (special.palette_updated>1) special.palette_updated = 1;
	// else if (exactMatch((char*)core.tag, "GBC"))  {
	// 	putInt("/tmp/dmg_grid_color",0xF79E);
	// 	special.palette_updated = 1;
	// }
}
static void Special_render(void) {
	if (special.palette_updated) Special_refreshDMGPalette();
}
static void Special_quit(void) {
	unlink("/tmp/dmg_grid_color"); // (not a shell and rm on every game's way out)
}
///////////////////////////////

static  int Option_getValueIndex(Option* item, const char* value) {
	if (!value) return 0;
	for (int i=0; i<item->count; i++) {
		if (!strcmp(item->values[i], value)) return i;
	}
	return 0;
}
static void Option_setValue(Option* item, const char* value) {
	// TODO: store previous value?
	item->value = Option_getValueIndex(item, value);
}

// TODO: does this also need to be applied to OptionList_vars()?
static const char* option_key_name[] = {
	"pcsx_rearmed_analog_combo", "DualShock Toggle Combo",
	NULL
};
static const char* getOptionNameFromKey(const char* key, const char* name) {
	char* _key = NULL;
	for (int i=0; (_key = (char*)option_key_name[i]); i+=2) {
		if (exactMatch((char*)key,_key)) return option_key_name[i+1];
	}
	return name;
}

// the following 3 functions always touch config.core, the rest can operate on arbitrary OptionLists
static void OptionList_init(const struct retro_core_option_definition *defs) {
	LOG_info("OptionList_init\n");
	int count;
	for (count=0; defs[count].key; count++);
	
	// LOG_info("count: %i\n", count);
	
	// TODO: add frontend options to this? so the can use the same override method? eg. minarch_*
	
	config.core.count = count;
	if (count) {
		config.core.options = calloc(count+1, sizeof(Option));
		
		for (int i=0; i<config.core.count; i++) {
			int len;
			const struct retro_core_option_definition *def = &defs[i];
			Option* item = &config.core.options[i];
			len = strlen(def->key) + 1;
		
			item->key = calloc(len, sizeof(char));
			strcpy(item->key, def->key);
			
			len = strlen(def->desc) + 1;
			item->name = calloc(len, sizeof(char));
			strcpy(item->name, getOptionNameFromKey(def->key,def->desc));
			
			if (def->info) {
				// the hint under the list gets three lines across the screen; when that's not enough
				// it says so, and A shows the whole text (in a smaller font, so even the longest fit)
				#define MORE_HINT "... (A for more)"
				len = strlen(def->info) + 1;
				item->desc = calloc(len + strlen(MORE_HINT), sizeof(char));
				strcpy(item->desc, def->info);
				int hint_width = SCALE1(FIXED_WIDTH/FIXED_SCALE - PADDING*2);
				GFX_wrapTextEnding(font.tiny, item->desc, hint_width, 3, MORE_HINT);

				item->full = calloc(len + 3, sizeof(char));
				strcpy(item->full, def->info);
				GFX_wrapText(font.small, item->full, hint_width, 12);
			}
		
			for (count=0; def->values[count].value; count++);
		
			item->count = count;
			item->values = calloc(count+1, sizeof(char*));
			item->labels = calloc(count+1, sizeof(char*));
	
			for (int j=0; j<count; j++) {
				const char* value = def->values[j].value;
				const char* label = def->values[j].label;
		
				len = strlen(value) + 1;
				item->values[j] = calloc(len, sizeof(char));
				strcpy(item->values[j], value);
		
				if (label) {
					len = strlen(label) + 1;
					item->labels[j] = calloc(len, sizeof(char));
					strcpy(item->labels[j], label);
				}
				else {
					item->labels[j] = item->values[j];
				}
				// printf("\t%s\n", item->labels[j]);
			}
			
			item->value = Option_getValueIndex(item, def->default_value);
			item->default_value = item->value;
			
			// LOG_info("\tINIT %s (%s) TO %s (%s)\n", item->name, item->key, item->labels[item->value], item->values[item->value]);
		}
	}
	// fflush(stdout);
}
static void OptionList_vars(const struct retro_variable *vars) {
	LOG_info("OptionList_vars\n");
	int count;
	for (count=0; vars[count].key; count++);
	
	config.core.count = count;
	if (count) {
		config.core.options = calloc(count+1, sizeof(Option));
	
		for (int i=0; i<config.core.count; i++) {
			int len;
			const struct retro_variable *var = &vars[i];
			Option* item = &config.core.options[i];

			len = strlen(var->key) + 1;
			item->key = calloc(len, sizeof(char));
			strcpy(item->key, var->key);
			
			len = strlen(var->value) + 1;
			item->var = calloc(len, sizeof(char));
			strcpy(item->var, var->value);
			
			char* tmp = strchr(item->var, ';');
			if (tmp && *(tmp+1)==' ') {
				*tmp = '\0';
				item->name = item->var;
				tmp += 2;
			}
			
			char* opt = tmp;
			for (count=0; (tmp=strchr(tmp, '|')); tmp++, count++);
			count += 1; // last entry after final '|'
		
			item->count = count;
			item->values = calloc(count+1, sizeof(char*));
			item->labels = calloc(count+1, sizeof(char*));

			tmp = opt;
			int j;
			for (j=0; (tmp=strchr(tmp, '|')); j++) {
				item->values[j] = opt;
				item->labels[j] = opt;
				*tmp = '\0';
				tmp += 1;
				opt = tmp; 
			}
			item->values[j] = opt;
			item->labels[j] = opt;
			
			// no native default_value support for retro vars
			item->value = 0;
			item->default_value = item->value;
			// printf("SET %s to %s (%i)\n", item->key, default_value, item->value); fflush(stdout);
		}
	}
	// fflush(stdout);
}
static void OptionList_reset(void) {
	if (!config.core.count) return;
	
	for (int i=0; i<config.core.count; i++) {
		Option* item = &config.core.options[i];
		if (item->var) {
			// values/labels are all points to var
			// so no need to free individually
			free(item->var);
		}
		else {
			if (item->desc) free(item->desc);
			if (item->full) free(item->full);
			for (int j=0; j<item->count; j++) {
				char* value = item->values[j];
				char* label = item->labels[j];
				if (label!=value) free(label);
				free(value);
			}
		}
		free(item->values);
		free(item->labels);
		free(item->key);
		free(item->name);
	}
	if (config.core.enabled_options) free(config.core.enabled_options);
	config.core.enabled_count = 0;
	free(config.core.options);
}

static Option* OptionList_getOption(OptionList* list, const char* key) {
	for (int i=0; i<list->count; i++) {
		Option* item = &list->options[i];
		if (!strcmp(item->key, key)) return item;
	}
	return NULL;
}
static int isCoreRumbleLevel(const char* key) {
	return exactMatch((char*)key, "gambatte_rumble_level") || exactMatch((char*)key, "pokemini_rumble_lv");
}
static char* OptionList_getOptionValue(OptionList* list, const char* key) {
	Option* item = OptionList_getOption(list, key);
	// if (item) LOG_info("\tGET %s (%s) = %s (%s)\n", item->name, item->key, item->labels[item->value], item->values[item->value]);
	
	if (item) return item->values[item->value];
	else LOG_warn("unknown option %s \n", key);
	return NULL;
}
static void OptionList_setOptionRawValue(OptionList* list, const char* key, int value) {
	Option* item = OptionList_getOption(list, key);
	if (item) {
		item->value = value;
		list->changed = 1;
		// LOG_info("\tRAW SET %s (%s) TO %s (%s)\n", item->name, item->key, item->labels[item->value], item->values[item->value]);
		// if (list->on_set) list->on_set(list, key);

		if (exactMatch((char*)core.tag, "GB") && containsString(item->key, "palette")) Special_updatedDMGPalette(3); // from options
	}
	else LOG_info("unknown option %s \n", key);
}
static void OptionList_setOptionValue(OptionList* list, const char* key, const char* value) {
	Option* item = OptionList_getOption(list, key);
	if (item) {
		Option_setValue(item, value);
		list->changed = 1;
		// LOG_info("\tSET %s (%s) TO %s (%s)\n", item->name, item->key, item->labels[item->value], item->values[item->value]);
		// if (list->on_set) list->on_set(list, key);
		
		if (exactMatch((char*)core.tag, "GB") && containsString(item->key, "palette")) Special_updatedDMGPalette(2); // from core
	}
	else LOG_info("unknown option %s \n", key);
}
// static void OptionList_setOptionVisibility(OptionList* list, const char* key, int visible) {
// 	Option* item = OptionList_getOption(list, key);
// 	if (item) item->visible = visible;
// 	else printf("unknown option %s \n", key); fflush(stdout);
// }

///////////////////////////////

static void Menu_beforeSleep(void);
static void Menu_afterSleep(void);

static void Menu_saveState(void);
static void Menu_saveStateNow(void);
static void Menu_loadState(void);

///////////////////////////////
// Rewind: while the Hold Rewind shortcut is bound, a state is kept every frame or few (more apart for bigger states)
// as its difference from the one before, with the runs of unchanged words left out. Holding the shortcut steps back
// through them, one per frame, without sound. The oldest go first when the buffer is full. It runs where core.run()
// does (the core thread when there is one), so nothing else touches the core meanwhile. Off for GPU cores, states too
// big to keep up with, and RetroAchievements hardcore.

#define REWIND_BUFFER_SIZE (32 * 1024 * 1024)
#define REWIND_MAX_STATE (2 * 1024 * 1024)
#define REWIND_MAX_ENTRIES 16384
#define REWIND_STEP_BYTES (256 * 1024) // one state per frame up to this size, then one per (size / this + 1) frames
#define REWIND_MIN_ZEROS 4 // shorter runs of unchanged words stay in the literal run

static int rewinding = 0; // the shortcut is held (set while polling input)
static volatile int rewind_reset_pending = 0;
static struct {
	int failed; // couldn't be set up for this game: stays off
	size_t size; // bytes, a whole number of words
	size_t state_size; // what the core said
	uint32_t* cur; // the newest kept state, whole
	uint32_t* tmp;
	uint32_t* packed; // scratch for one packed difference
	uint8_t* buffer;
	struct { uint32_t offset, length; } entries[REWIND_MAX_ENTRIES];
	int first, count; // oldest entry, how many
	uint32_t head; // where the next one goes
	int have_cur;
	int interval, frame;
} rw;

static void Rewind_reset(void) { rewind_reset_pending = 1; }
static void Rewind_free(void) {
	free(rw.cur); free(rw.tmp); free(rw.packed); free(rw.buffer);
	rw.cur = rw.tmp = rw.packed = NULL; rw.buffer = NULL;
	rw.size = 0;
}
static int Rewind_wanted(void) {
	if (rw.failed || HW_active() || RA_isHardcore()) return 0;
	return config.shortcuts[SHORTCUT_HOLD_REWIND].local!=BTN_ID_NONE;
}
static int Rewind_setup(void) {
	size_t state_size = core.serialize_size();
	if (!state_size || state_size>REWIND_MAX_STATE) {
		LOG_info("rewind: off for this game (state is %zu bytes)\n", state_size);
		rw.failed = 1;
		return 0;
	}
	rw.count = rw.first = 0; rw.head = 0; rw.have_cur = 0; rw.frame = 0; // (a new size starts a new history)
	if (rw.buffer && state_size<=rw.size) { rw.state_size = state_size; return 1; }
	Rewind_free();
	rw.size = (state_size + 3) & ~(size_t)3;
	rw.state_size = state_size;
	rw.cur = calloc(1, rw.size);
	rw.tmp = calloc(1, rw.size);
	rw.packed = malloc(rw.size * 2 + 16); // worst case: every word, plus a header pair per 4 words
	rw.buffer = malloc(REWIND_BUFFER_SIZE);
	if (!rw.cur || !rw.tmp || !rw.packed || !rw.buffer) {
		LOG_error("rewind: couldn't allocate memory\n");
		Rewind_free();
		rw.failed = 1;
		return 0;
	}
	rw.interval = 1 + (int)(state_size / REWIND_STEP_BYTES);
	rw.count = rw.first = 0; rw.head = 0; rw.have_cur = 0; rw.frame = 0;
	LOG_info("rewind: %zu byte states, one every %i frame(s)\n", state_size, rw.interval);
	return 1;
}

// a ^ b, as (unchanged words, changed words, the changed words ^) runs; returns bytes written
static uint32_t Rewind_pack(const uint32_t* a, const uint32_t* b, uint32_t* out, size_t words) {
	uint32_t* o = out;
	size_t i = 0;
	while (i<words) {
		size_t z = i;
		while (z<words && a[z]==b[z]) z++;
		if (z>=words) break; // the rest is unchanged
		size_t k = z, last = z, zeros = 0;
		while (k<words) { // until a long enough unchanged run
			if (a[k]!=b[k]) { zeros = 0; last = k + 1; }
			else if (++zeros>=REWIND_MIN_ZEROS) break;
			k++;
		}
		*o++ = z - i;
		*o++ = last - z;
		for (k=z; k<last; k++) *o++ = a[k] ^ b[k];
		i = last;
	}
	return (o - out) * 4;
}
// state ^= the packed difference
static void Rewind_unpack(uint32_t* state, const uint32_t* in, uint32_t length, size_t words) {
	const uint32_t* end = in + length / 4;
	size_t i = 0;
	while (in+2<=end) {
		i += *in++;
		uint32_t lit = *in++;
		if (i+lit>words || in+lit>end) return; // (can't happen: it was packed for this size)
		while (lit--) state[i++] ^= *in++;
	}
}

static void Rewind_drop(void) { rw.first = (rw.first + 1) % REWIND_MAX_ENTRIES; rw.count--; }
static void Rewind_push(uint32_t length) {
	if (length>REWIND_BUFFER_SIZE/4) return; // (a state that different every time isn't worth keeping)
	if (rw.head+length>REWIND_BUFFER_SIZE) { // round to the start: what's past here is the oldest, and goes
		while (rw.count && rw.entries[rw.first].offset>=rw.head) Rewind_drop();
		rw.head = 0;
	}
	uint32_t from = rw.head, to = rw.head + length;
	// the oldest go first: any whose bytes this would overwrite, or to free a slot
	while (rw.count) {
		uint32_t o = rw.entries[rw.first].offset, l = rw.entries[rw.first].length;
		if (rw.count==REWIND_MAX_ENTRIES || (o<to && from<o+l)) Rewind_drop();
		else break;
	}
	memcpy(rw.buffer+from, rw.packed, length);
	int slot = (rw.first + rw.count) % REWIND_MAX_ENTRIES;
	rw.entries[slot].offset = from;
	rw.entries[slot].length = length;
	rw.count++;
	rw.head = to;
}
static void Rewind_capture(void) {
	if (++rw.frame<rw.interval && rw.have_cur) return;
	rw.frame = 0;
	if (core.serialize_size()!=rw.state_size && !Rewind_setup()) return;
	memset((uint8_t*)rw.tmp + rw.state_size, 0, rw.size - rw.state_size); // (only the rounding past the state: the core fills the rest)
	if (!core.serialize(rw.tmp, rw.state_size)) return;
	if (rw.have_cur) Rewind_push(Rewind_pack(rw.tmp, rw.cur, rw.packed, rw.size / 4));
	uint32_t* t = rw.cur; rw.cur = rw.tmp; rw.tmp = t;
	rw.have_cur = 1;
}
static int Rewind_step(void) { // back one kept state; 0 when there's nothing to go back to
	if (!rw.have_cur) return 0;
	if (rw.count) {
		int slot = (rw.first + rw.count - 1) % REWIND_MAX_ENTRIES;
		Rewind_unpack(rw.cur, (uint32_t*)(rw.buffer + rw.entries[slot].offset), rw.entries[slot].length, rw.size / 4);
		rw.count--;
		rw.head = rw.entries[slot].offset; // (its space is free again)
	}
	// (with none left this stays on the oldest one)
	rw.frame = 0;
	return core.unserialize(rw.cur, rw.state_size);
}
static void runFrame(void) { // core.run(), with rewind around it
	if (core.audio_buffer_status) {
		int percent = SND_bufferPercent();
		core.audio_buffer_status(!fast_forward, percent, percent<25); // (fast forward drops sound anyway)
	}
	if (rewind_reset_pending) {
		rewind_reset_pending = 0;
		rw.count = rw.first = 0; rw.head = 0; rw.have_cur = 0; rw.frame = 0;
	}
	if (!Rewind_wanted()) {
		rewinding = 0;
		if (rw.buffer) { Rewind_free(); rw.have_cur = 0; rw.count = rw.first = 0; rw.head = 0; }
		core.run();
		return;
	}
	if (!rw.buffer && !Rewind_setup()) { core.run(); return; }
	if (rewinding && Rewind_step()) {
		core.run(); // draws the earlier frame (muted, with no buttons held)
		return;
	}
	core.run();
	Rewind_capture();
}

static int setFastForward(int enable) {
	if (!fast_forward && enable && thread_video) {
		// LOG_info("entered fast forward with threaded core...\n");
		was_threaded = 1;
		toggle_thread = 1;
	}
	else if (fast_forward && !enable && !thread_video && was_threaded) {
		// LOG_info("exited fast forward with previously threaded core...\n");
		was_threaded = 0;
		toggle_thread = 1;
	}
	fast_forward = enable;
	return enable;
}

static uint32_t buttons = 0; // RETRO_DEVICE_ID_JOYPAD_* buttons
static int ignore_menu = 0;
static void Switcher_saveAndQuit(void);
static void input_poll_callback(void) {
	if (quit) return; // (a core may run a little more as it's unloaded, with the settings and sound already gone)
	PAD_poll();

	static int show_setting = 0; // kept between polls, so the bar stays up while the buttons are held and its steps click
	PWR_update(NULL, &show_setting, Menu_beforeSleep, Menu_afterSleep);
	GFX_settingOverGame(show_setting);

	// I _think_ this can stay as is...
	static uint32_t menu_down_at = 0;
	static int switcher_ready = 0;
	if (PAD_justPressed(BTN_MENU)) {
		ignore_menu = 0;
		switcher_ready = 0;
		menu_down_at = SDL_GetTicks();
		if (RA_dismissNotification()) ignore_menu = 1; // a popup's up: MENU clears it instead of opening the menu
	}
	if (PAD_isPressed(BTN_MENU) && (PAD_isPressed(BTN_PLUS) || PAD_isPressed(BTN_MINUS))) {
		ignore_menu = 1;
	}
	
	if (PAD_justPressed(BTN_POWER)) {
		if (thread_video) {
			// LOG_info("pressed power with threaded core...\n");
			was_threaded = 1;
			toggle_thread = 1;
		}
	}
	else if (PAD_justReleased(BTN_POWER)) {
		if (!thread_video && was_threaded) {
			// LOG_info("released power with previously threaded core before power off...\n");
			was_threaded = 0;
			toggle_thread = 1;
		}
	}
	
	rewinding = 0; // (held again below, while its button is)
	static int toggled_ff_on = 0; // this logic only works because TOGGLE_FF is before HOLD_FF in the menu...
	for (int i=0; i<SHORTCUT_COUNT; i++) {
		ButtonMapping* mapping = &config.shortcuts[i];
		int btn = 1 << mapping->local;
		if (btn==BTN_NONE) continue; // not bound
		if (!mapping->mod || PAD_isPressed(BTN_MENU)) {
			if (i==SHORTCUT_TOGGLE_FF) {
				if (PAD_justPressed(btn)) {
					toggled_ff_on = setFastForward(!fast_forward);
					if (mapping->mod) ignore_menu = 1;
					break;
				}
				else if (PAD_justReleased(btn)) {
					if (mapping->mod) ignore_menu = 1;
					break;
				}
			}
			else if (i==SHORTCUT_HOLD_REWIND) {
				rewinding = PAD_isPressed(btn);
				if (rewinding && mapping->mod && PAD_justPressed(btn)) ignore_menu = 1;
			}
			else if (i==SHORTCUT_HOLD_FF) {
				// don't allow turn off fast_forward with a release of the hold button 
				// if it was initially turned on with the toggle button
				if (PAD_justPressed(btn) || (!toggled_ff_on && PAD_justReleased(btn))) {
					fast_forward = setFastForward(PAD_isPressed(btn));
					if (mapping->mod) ignore_menu = 1; // very unlikely but just in case
				}
			}
			else if (PAD_justPressed(btn)) {
				switch (i) {
					case SHORTCUT_SAVE_STATE: Menu_saveStateNow(); break;
					case SHORTCUT_LOAD_STATE: Menu_loadState(); break;
					case SHORTCUT_RESET_GAME: core.reset(); Rewind_reset(); break;
					case SHORTCUT_SAVE_QUIT:
						Menu_saveStateNow();
						quit = 1;
						break;
					case SHORTCUT_CYCLE_SCALE:
						screen_scaling += 1;
						int count = config.frontend.options[FE_OPT_SCALING].count;
						if (screen_scaling>=count) screen_scaling -= count;
						Config_syncFrontend(config.frontend.options[FE_OPT_SCALING].key, screen_scaling);
						break;
					case SHORTCUT_CYCLE_EFFECT:
						screen_effect += 1;
						if (screen_effect>=EFFECT_COUNT) screen_effect -= EFFECT_COUNT;
						Config_syncFrontend(config.frontend.options[FE_OPT_EFFECT].key, screen_effect);
						break;
					default: break;
				}
				
				if (mapping->mod) ignore_menu = 1;
			}
		}
	}
	
	// any other button while MENU is down makes it a combo (eg. MENU + volume for brightness), not a menu press
	if (PAD_isPressed(BTN_MENU) && !PAD_justPressed(BTN_MENU) && PAD_justPressed(BTN_ANY)) ignore_menu = 1;
	// A gentle cue at the threshold says the switcher is ready; releasing MENU still performs the save and opens it.
	if (!ignore_menu && !switcher_ready && PAD_isPressed(BTN_MENU) && SDL_GetTicks()-menu_down_at>=SWITCHER_HOLD_MS) {
		switcher_ready = 1;
		VIB_pulse(32768, 60);
	}
	
	// held, then let go: off to the game switcher
	if (!ignore_menu && PAD_justReleased(BTN_MENU) && SDL_GetTicks()-menu_down_at>=SWITCHER_HOLD_MS) {
		ignore_menu = 1;
		if (thread_video) { // this is the core's thread: pause it, and the main thread saves (as the menu does)
			pthread_mutex_lock(&core_mx);
			should_run_core = 0;
			pthread_mutex_unlock(&core_mx);
			switcher_requested = 1;
		}
		else Switcher_saveAndQuit();
	}
	
	if (!ignore_menu && PAD_justReleased(BTN_MENU)) {
		show_menu = 1;
		
		if (thread_video) {
			pthread_mutex_lock(&core_mx);
			should_run_core = 0;
			pthread_mutex_unlock(&core_mx);
		}
	}
	
	// TODO: figure out how to ignore button when MENU+button is handled first
	// TODO: array size of LOCAL_ whatever that macro is
	// TODO: then split it into two loops
	// TODO: first check for MENU+button
	// TODO: when found mark button the array
	// TODO: then check for button
	// TODO: only modify if absent from array
	// TODO: the shortcuts loop above should also contribute to the array
	
	buttons = 0;
	for (int i=0; config.controls[i].name; i++) {
		ButtonMapping* mapping = &config.controls[i];
		int btn = 1 << mapping->local;
		if (btn==BTN_NONE) continue; // present buttons can still be unbound
		if (gamepad_type==0) {
			switch(btn) {
				case BTN_DPAD_UP: 		btn = BTN_UP; break;
				case BTN_DPAD_DOWN: 	btn = BTN_DOWN; break;
				case BTN_DPAD_LEFT: 	btn = BTN_LEFT; break;
				case BTN_DPAD_RIGHT: 	btn = BTN_RIGHT; break;
			}
		}
		if (PAD_isPressed(btn) && (!mapping->mod || PAD_isPressed(BTN_MENU))) {
			buttons |= 1 << mapping->retro;
			if (mapping->mod) ignore_menu = 1;
		}
		//  && !PWR_ignoreSettingInput(btn, show_setting)
	}
	
	// held on its side for a vertical game: up on the screen is another way on the d-pad (for core_rotation 1 the
	// screen's right edge is up, so the d-pad's right is up; 3 is the other way round)
	if (vertical_games==VERTICAL_SIDEWAYS && (core_rotation & 1)) {
		#define DPAD(id) ((buttons >> RETRO_DEVICE_ID_JOYPAD_##id) & 1)
		int up = DPAD(UP), down = DPAD(DOWN), left = DPAD(LEFT), right = DPAD(RIGHT);
		buttons &= ~((1 << RETRO_DEVICE_ID_JOYPAD_UP) | (1 << RETRO_DEVICE_ID_JOYPAD_DOWN) | (1 << RETRO_DEVICE_ID_JOYPAD_LEFT) | (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT));
		int n_up, n_right, n_down, n_left;
		if (core_rotation==1) { n_up = right; n_right = down; n_down = left; n_left = up; }
		else { n_up = left; n_right = up; n_down = right; n_left = down; }
		buttons |= (n_up << RETRO_DEVICE_ID_JOYPAD_UP) | (n_down << RETRO_DEVICE_ID_JOYPAD_DOWN) | (n_left << RETRO_DEVICE_ID_JOYPAD_LEFT) | (n_right << RETRO_DEVICE_ID_JOYPAD_RIGHT);
		#undef DPAD
	}
	// if (buttons) LOG_info("buttons: %i\n", buttons);
}
static int16_t input_state_callback(unsigned port, unsigned device, unsigned index, unsigned id) {
	if (rewinding) return 0; // a frame shown while rewinding isn't played
	if (port==0 && device==RETRO_DEVICE_JOYPAD && index==0) {
		if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return buttons;
		return (buttons >> id) & 1;
	}
	else if (port==0 && device==RETRO_DEVICE_ANALOG) {
		if (index==RETRO_DEVICE_INDEX_ANALOG_LEFT) {
			if (id==RETRO_DEVICE_ID_ANALOG_X) return pad.laxis.x;
			else if (id==RETRO_DEVICE_ID_ANALOG_Y) return pad.laxis.y;
		}
		else if (index==RETRO_DEVICE_INDEX_ANALOG_RIGHT) {
			if (id==RETRO_DEVICE_ID_ANALOG_X) return pad.raxis.x;
			else if (id==RETRO_DEVICE_ID_ANALOG_Y) return pad.raxis.y;
		}
	}
	return 0;
}
///////////////////////////////

static void Input_init(const struct retro_input_descriptor *vars) {
	static int input_initialized = 0;
	if (input_initialized) return;

	LOG_info("Input_init\n");
	
	config.controls = core_button_mapping[0].name ? core_button_mapping : default_button_mapping;
	
	puts("---------------------------------");

	const char* core_button_names[RETRO_BUTTON_COUNT] = {0};
	int present[RETRO_BUTTON_COUNT];
	int core_mapped = 0;
	if (vars) {
		core_mapped = 1;
		// identify buttons available in this core
		for (int i=0; vars[i].description; i++) {
			const struct retro_input_descriptor* var = &vars[i];
			if (var->port!=0 || var->device!=RETRO_DEVICE_JOYPAD || var->index!=0) continue;

			// TODO: don't ignore unavailable buttons, just override them to BTN_ID_NONE!
			if (var->id>=RETRO_BUTTON_COUNT) {
				printf("UNAVAILABLE: %s\n", var->description); fflush(stdout);
				continue;
			}
			else {
				printf("PRESENT    : %s\n", var->description); fflush(stdout);
			}
			present[var->id] = 1;
			core_button_names[var->id] = var->description;
		}
	}
	
	puts("---------------------------------");

	for (int i=0;default_button_mapping[i].name; i++) {
		ButtonMapping* mapping = &default_button_mapping[i];
		LOG_info("DEFAULT %s (%s): <%s>\n", core_button_names[mapping->retro], mapping->name, (mapping->local==BTN_ID_NONE ? "NONE" : device_button_names[mapping->local]));
		if (core_button_names[mapping->retro]) mapping->name = (char*)core_button_names[mapping->retro];
	}
	
	puts("---------------------------------");

	for (int i=0; config.controls[i].name; i++) {
		ButtonMapping* mapping = &config.controls[i];
		mapping->default_ = mapping->local;

		// ignore mappings that aren't available in this core
		if (core_mapped && !present[mapping->retro]) {
			mapping->ignore = 1;
			continue;
		}
		LOG_info("%s: <%s> (%i:%i)\n", mapping->name, (mapping->local==BTN_ID_NONE ? "NONE" : device_button_names[mapping->local]), mapping->local, mapping->retro);
	}
	
	puts("---------------------------------");
	input_initialized = 1;
}

#define RUMBLE_PORT_COUNT 4
static uint16_t rumble_channels[RUMBLE_PORT_COUNT][2];
static bool set_rumble_state(unsigned port, enum retro_rumble_effect effect, uint16_t strength) {
	if (port>=RUMBLE_PORT_COUNT || (effect!=RETRO_RUMBLE_STRONG && effect!=RETRO_RUMBLE_WEAK)) return false;
	rumble_channels[port][effect==RETRO_RUMBLE_WEAK] = strength;

	// The A30 has one motor. Keep the variable low-frequency/strong channel intact, and mix the high-frequency/weak
	// channel at half strength instead of letting its common 0xffff on/off value flatten everything to maximum.
	unsigned mixed = 0;
	for (int i=0; i<RUMBLE_PORT_COUNT; i++) {
		unsigned strong = rumble_channels[i][0];
		unsigned weak = rumble_channels[i][1] / 2;
		unsigned level = MAX(strong, weak);
		if (level>mixed) mixed = level;
	}
	// gpSP sends strong at half of weak, so what comes out above is half of what it asked for
	if (exactMatch((char*)core.name, "gpsp")) mixed = MIN(mixed * 2, 65535);
	mixed = mixed * rumble_level / 10;
	VIB_setStrength(mixed);
	return true;
}
// the core's memory layout, which RetroAchievements needs to find each console's RAM
static struct retro_memory_map memory_map = {0};
static void saveMemoryMap(const struct retro_memory_map* map) {
	if (memory_map.descriptors) free((void*)memory_map.descriptors);
	struct retro_memory_descriptor* copy = map->num_descriptors ? malloc(sizeof(struct retro_memory_descriptor) * map->num_descriptors) : NULL;
	if (copy) memcpy(copy, map->descriptors, sizeof(struct retro_memory_descriptor) * map->num_descriptors);
	memory_map.descriptors = copy;
	memory_map.num_descriptors = copy ? map->num_descriptors : 0;
}
static void getCoreMemory(unsigned id, uint8_t** data, size_t* size) {
	*data = core.get_memory_data ? core.get_memory_data(id) : NULL;
	*size = core.get_memory_size ? core.get_memory_size(id) : 0;
}

static bool environment_callback(unsigned cmd, void *data) { // copied from picoarch initially
	// LOG_info("environment_callback: %i\n", cmd);
	
	switch(cmd) {
	case RETRO_ENVIRONMENT_SET_ROTATION: { /* 1 */
		core_rotation = data ? (*(const unsigned *)data & 3) : 0;
		LOG_info("RETRO_ENVIRONMENT_SET_ROTATION %i\n", core_rotation); // turned here (see rotateFrame)
		config.frontend.options[FE_OPT_VERTICAL].lock = !(core_rotation & 1);
		renderer.dst_p = 0;
		break;
	}
	case RETRO_ENVIRONMENT_GET_OVERSCAN: { /* 2 */
		bool *out = (bool *)data;
		if (out)
			*out = true;
		break;
	}
	case RETRO_ENVIRONMENT_GET_CAN_DUPE: { /* 3 */
		bool *out = (bool *)data;
		if (out)
			*out = true;
		break;
	}
	case RETRO_ENVIRONMENT_SET_MESSAGE: { /* 6 */
		const struct retro_message *message = (const struct retro_message*)data;
		if (message) LOG_info("%s\n", message->msg);
		break;
	}
	case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL: { /* 8 */
		// puts("RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL");
		// TODO: used by fceumm at least
	}
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: { /* 9 */
		const char **out = (const char **)data;
		if (out) {
			*out = core.bios_dir;
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_HW_RENDER: { /* 14 */
		return getenv("MINARCH_GLES") && data && HW_set((struct retro_hw_render_callback*)data);
	}
	case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: { /* 56 */
		if (!getenv("MINARCH_GLES") || !data) return false;
		*(unsigned*)data = RETRO_HW_CONTEXT_OPENGLES2;
		return true;
	}
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: { /* 10 */
		const enum retro_pixel_format *format = (enum retro_pixel_format *)data;

		// (a GPU core's frames come back as RGB565 whatever it draws in, see hwrender.c)
		if (*format != RETRO_PIXEL_FORMAT_RGB565 && !(*format==RETRO_PIXEL_FORMAT_XRGB8888 && getenv("MINARCH_GLES"))) { // TODO: pull from platform.h?
			/* 565 is only supported format */
			return false;
			// downsample = 1; // TODO: not ready for primetime yet
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS: { /* 11 */
		// puts("RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS\n");
		Input_init((const struct retro_input_descriptor *)data);
		return false;
	} break;
	case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE: { /* 13 */
		const struct retro_disk_control_callback *var =
			(const struct retro_disk_control_callback *)data;

		if (var) {
			memset(&disk_control_ext, 0, sizeof(struct retro_disk_control_ext_callback));
			memcpy(&disk_control_ext, var, sizeof(struct retro_disk_control_callback));
		}
		break;
	}

	// TODO: this is called whether using variables or options
	case RETRO_ENVIRONMENT_GET_VARIABLE: { /* 15 */
		// puts("RETRO_ENVIRONMENT_GET_VARIABLE ");
		struct retro_variable *var = (struct retro_variable *)data;
		if (var && var->key) {
			var->value = OptionList_getOptionValue(&config.core, var->key);
			if (isCoreRumbleLevel(var->key)) var->value = "10";
			// printf("\t%s = %s\n", var->key, var->value);
		}
		// fflush(stdout);
		break;
	}
	// TODO: I think this is where the core reports its variables (the precursor to options)
	// TODO: this is called if RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION sets out to 0
	// TODO: not used by anything yet
	case RETRO_ENVIRONMENT_SET_VARIABLES: { /* 16 */
		// puts("RETRO_ENVIRONMENT_SET_VARIABLES");
		const struct retro_variable *vars = (const struct retro_variable *)data;
		if (vars) {
			OptionList_reset();
			OptionList_vars(vars);
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: { /* 18 */
		bool flag = *(bool*)data;
		// LOG_info("%i: RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: %i\n", cmd, flag);
		break;
	}
	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: { /* 17 */
		bool *out = (bool *)data;
		if (out) {
			*out = config.core.changed;
			config.core.changed = 0;
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK: { /* 21 */
		// LOG_info("%i: RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK\n", cmd);
		break;
	}
	case RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK: { /* 22 */
		// LOG_info("%i: RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK\n", cmd);
		break;
	}
	case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE: { /* 23 */
	        struct retro_rumble_interface *iface = (struct retro_rumble_interface*)data;

	        // LOG_info("Setup rumble interface.\n");
	        iface->set_rumble_state = set_rumble_state;
		break;
	}
	case RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES: {
		unsigned *out = (unsigned *)data;
		if (out)
			*out = (1 << RETRO_DEVICE_JOYPAD) | (1 << RETRO_DEVICE_ANALOG);
		break;
	}
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: { /* 27 */
		struct retro_log_callback *log_cb = (struct retro_log_callback *)data;
		if (log_cb)
			log_cb->log = (void (*)(enum retro_log_level, const char*, ...))LOG_note; // same difference
		break;
	}
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: { /* 31 */
		const char **out = (const char **)data;
		if (out)
			*out = core.saves_dir; // save_dir;
		break;
	}
	case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO: { /* 35 */
		// LOG_info("RETRO_ENVIRONMENT_SET_CONTROLLER_INFO\n");
		const struct retro_controller_info *infos = (const struct retro_controller_info *)data;
		if (infos) {
			// TODO: store to gamepad_values/gamepad_labels for gamepad_device
			const struct retro_controller_info *info = &infos[0];
			for (int i=0; i<info->num_types; i++) {
				const struct retro_controller_description *type = &info->types[i];
				if (exactMatch((char*)type->desc,"dualshock")) { // currently only enabled for PlayStation
					has_custom_controllers = 1;
					break;
				}
				// printf("\t%i: %s\n", type->id, type->desc);
			}
		}
		fflush(stdout);
		return false; // TODO: tmp
		break;
	}
	// RETRO_ENVIRONMENT_SET_MEMORY_MAPS (36 | RETRO_ENVIRONMENT_EXPERIMENTAL)
	// RETRO_ENVIRONMENT_GET_LANGUAGE 39
	case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER: { /* (40 | RETRO_ENVIRONMENT_EXPERIMENTAL) */
		// puts("RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER");
		break;
	}
	
	case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: { /* 32 */
		// an N64 game sets its own sample rate, once it's running: heard at the wrong one the sound runs fast and dry
		if (!HW_active() || !data) return false;
		const struct retro_system_av_info* info = (const struct retro_system_av_info*)data;
		core.sample_rate = info->timing.sample_rate;
		SND_setRate(core.sample_rate);
		return true;
	}
	case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE: {
		// fixes fbneo save state graphics corruption
		// puts("RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE");
		int *out_p = (int *)data;
		if (out_p) {
			int out = 0;
			if (!hw_skip) out |= RETRO_AV_ENABLE_VIDEO;
			out |= RETRO_AV_ENABLE_AUDIO;
			*out_p = out;
		}
		break;
	}
	
	// RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS (42 | RETRO_ENVIRONMENT_EXPERIMENTAL)
	// RETRO_ENVIRONMENT_GET_VFS_INTERFACE (45 | RETRO_ENVIRONMENT_EXPERIMENTAL)
	// RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE (47 | RETRO_ENVIRONMENT_EXPERIMENTAL)
	// RETRO_ENVIRONMENT_GET_INPUT_BITMASKS (51 | RETRO_ENVIRONMENT_EXPERIMENTAL)
	case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS: { /* 51 | RETRO_ENVIRONMENT_EXPERIMENTAL */
		bool *out = (bool *)data;
		if (out)
			*out = true;
		break;
	}
	case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: { /* 52 */
		// puts("RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION");
		unsigned *out = (unsigned *)data;
		if (out)
			*out = 1;
		break;
	}
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS: { /* 53 */
		// puts("RETRO_ENVIRONMENT_SET_CORE_OPTIONS");
		if (data) {
			OptionList_reset();
			OptionList_init((const struct retro_core_option_definition *)data); 
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL: { /* 54 */
		// puts("RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL");
		const struct retro_core_options_intl *options = (const struct retro_core_options_intl *)data;
		if (options && options->us) {
			OptionList_reset();
			OptionList_init(options->us);
		}
		break;
	}
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY: { /* 55 */
		// puts("RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY");
		// const struct retro_core_option_display *display = (const struct retro_core_option_display *)data;
	// 	if (display) OptionList_setOptionVisibility(&config.core, display->key, display->visible);
		break;
	}
	case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: { /* 57 */
		unsigned *out =	(unsigned *)data;
		if (out) *out = 1;
		break;
	}
	case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: { /* 58 */
		const struct retro_disk_control_ext_callback *var =
			(const struct retro_disk_control_ext_callback *)data;

		if (var) {
			memcpy(&disk_control_ext, var, sizeof(struct retro_disk_control_ext_callback));
		}
		break;
	}
	// TODO: RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION 59
	case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK: { /* 62 */
		// how full the sound buffer is, before each frame: with its Frameskip option on, a core (mGBA and the arcade
		// cores, for example) skips drawing a frame when the sound is about to run dry, instead of crackling
		const struct retro_audio_buffer_status_callback *cb = (const struct retro_audio_buffer_status_callback *)data;
		core.audio_buffer_status = cb ? cb->callback : NULL;
		break;
	}
	case RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY: { /* 63 */
		break; // (accepted: the buffer here is already a few frames long)
	}

	// TODO: RETRO_ENVIRONMENT_SET_FASTFORWARDING_OVERRIDE 64
	case RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE: { /* 65 */
		// const struct retro_system_content_info_override* info = (const struct retro_system_content_info_override* )data;
		// if (info) LOG_info("has overrides");
		break;
	}
	// RETRO_ENVIRONMENT_GET_GAME_INFO_EXT 66
	// TODO: RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK 69
	// used by fceumm
	// TODO: used by gambatte for L/R palette switching (seems like it needs to return true even if data is NULL to indicate support)
	case RETRO_ENVIRONMENT_SET_VARIABLE: {
		// puts("RETRO_ENVIRONMENT_SET_VARIABLE");
		const struct retro_variable *var = (const struct retro_variable *)data;
		if (var && var->key) {
			// printf("\t%s = %s\n", var->key, var->value);
			OptionList_setOptionValue(&config.core, var->key, var->value);
			break;
		}

		int *out = (int *)data;
		if (out) *out = 1;
		
		break;
	}
	
	// unused
	// case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK: {
	// 	puts("RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK"); fflush(stdout);
	// 	break;
	// }
	// case RETRO_ENVIRONMENT_GET_THROTTLE_STATE: {
	// 	puts("RETRO_ENVIRONMENT_GET_THROTTLE_STATE"); fflush(stdout);
	// 	break;
	// }
	// case RETRO_ENVIRONMENT_GET_FASTFORWARDING: {
	// 	puts("RETRO_ENVIRONMENT_GET_FASTFORWARDING"); fflush(stdout);
	// 	break;
	// };
	
	case RETRO_ENVIRONMENT_SET_MEMORY_MAPS: {
		if (data) saveMemoryMap((const struct retro_memory_map*)data);
		break;
	}
	
	default:
		// LOG_debug("Unsupported environment cmd: %u\n", cmd);
		return false;
	}
	return true;
}

///////////////////////////////

static void hdmimon(void) {
	// handle HDMI change
	static int had_hdmi = -1;
	int has_hdmi = GetHDMI();
	if (had_hdmi==-1) had_hdmi = has_hdmi;
	if (has_hdmi!=had_hdmi) {
		had_hdmi = has_hdmi;

		LOG_info("restarting after HDMI change...\n");
		Menu_beforeSleep();
		sleep(4);
		show_menu = 0;
		quit = 1;
	}
}

///////////////////////////////

// TODO: this is a dumb API
SDL_Surface* digits;
#define DIGIT_WIDTH 9
#define DIGIT_HEIGHT 8
#define DIGIT_TRACKING -2
enum {
	DIGIT_SLASH = 10,
	DIGIT_DOT,
	DIGIT_PERCENT,
	DIGIT_X,
	DIGIT_OP, // (
	DIGIT_CP, // )
	DIGIT_COUNT,
};
#define DIGIT_SPACE DIGIT_COUNT
static void MSG_init(void) {
	digits = SDL_CreateRGBSurface(SDL_SWSURFACE,SCALE2(DIGIT_WIDTH*DIGIT_COUNT,DIGIT_HEIGHT),FIXED_DEPTH, 0,0,0,0);
	SDL_FillRect(digits, NULL, RGB_BLACK);
	
	SDL_Surface* digit;
	char* chars[] = { "0","1","2","3","4","5","6","7","8","9","/",".","%","x","(",")", NULL };
	char* c;
	int i = 0;
	while ((c = chars[i])) {
		digit = TTF_RenderUTF8_Blended(font.tiny, c, COLOR_WHITE);
		SDL_BlitSurface(digit, NULL, digits, &(SDL_Rect){ (i * SCALE1(DIGIT_WIDTH)) + (SCALE1(DIGIT_WIDTH) - digit->w)/2, (SCALE1(DIGIT_HEIGHT) - digit->h)/2});
		SDL_FreeSurface(digit);
		i += 1;
	}
}
static int MSG_blitChar(int n, int x, int y) {
	if (n!=DIGIT_SPACE) SDL_BlitSurface(digits, &(SDL_Rect){n*SCALE1(DIGIT_WIDTH),0,SCALE2(DIGIT_WIDTH,DIGIT_HEIGHT)}, screen, &(SDL_Rect){x,y});
	return x + SCALE1(DIGIT_WIDTH + DIGIT_TRACKING);
}
static int MSG_blitInt(int num, int x, int y) {
	int i = num;
	int n;
	
	if (i > 999) {
		n = i / 1000;
		i -= n * 1000;
		x = MSG_blitChar(n,x,y);
	}
	if (i > 99) {
		n = i / 100;
		i -= n * 100;
		x = MSG_blitChar(n,x,y);
	}
	else if (num>99) {
		x = MSG_blitChar(0,x,y);
	}
	if (i > 9) {
		n = i / 10;
		i -= n * 10;
		x = MSG_blitChar(n,x,y);
	}
	else if (num>9) {
		x = MSG_blitChar(0,x,y);
	}
	
	n = i;
	x = MSG_blitChar(n,x,y);
	
	return x;
}
static int MSG_blitDouble(double num, int x, int y) {
	int i = num;
	int r = (num-i) * 10;
	int n;
	
	x = MSG_blitInt(i, x,y);

	n = DIGIT_DOT;
	x = MSG_blitChar(n,x,y);
	
	n = r;
	x = MSG_blitChar(n,x,y);
	return x;
}
static void MSG_quit(void) {
	SDL_FreeSurface(digits);
}

///////////////////////////////

static const char* bitmap_font[] = {
	['0'] = 
		" 111 "
		"1   1"
		"1   1"
		"1  11"
		"1 1 1"
		"11  1"
		"1   1"
		"1   1"
		" 111 ",
	['1'] =
		"   1 "
		" 111 "
		"   1 "
		"   1 "
		"   1 "
		"   1 "
		"   1 "
		"   1 "
		"   1 ",
	['2'] =
		" 111 "
		"1   1"
		"    1"
		"   1 "
		"  1  "
		" 1   "
		"1    "
		"1    "
		"11111",
	['3'] =
		" 111 "
		"1   1"
		"    1"
		"    1"
		" 111 "
		"    1"
		"    1"
		"1   1"
		" 111 ",
	['4'] =
		"1   1"
		"1   1"
		"1   1"
		"1   1"
		"1   1"
		"1   1"
		"11111"
		"    1"
		"    1",
	['5'] =
		"11111"
		"1    "
		"1    "
		"1111 "
		"    1"
		"    1"
		"    1"
		"1   1"
		" 111 ",
	['6'] =
		" 111 "
		"1    "
		"1    "
		"1111 "
		"1   1"
		"1   1"
		"1   1"
		"1   1"
		" 111 ",
	['7'] =
		"11111"
		"    1"
		"    1"
		"   1 "
		"  1  "
		"  1  "
		"  1  "
		"  1  "
		"  1  ",
	['8'] =
		" 111 "
		"1   1"
		"1   1"
		"1   1"
		" 111 "
		"1   1"
		"1   1"
		"1   1"
		" 111 ",
	['9'] =
		" 111 "
		"1   1"
		"1   1"
		"1   1"
		"1   1"
		" 1111"
		"    1"
		"    1"
		" 111 ",
	['.'] = 
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		" 11  "
		" 11  ",
	[','] = 
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		"  1  "
		"  1  "
		" 1   ",
	[' '] = 
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		"     "
		"     ",
	['('] = 
		"   1 "
		"  1  "
		" 1   "
		" 1   "
		" 1   "
		" 1   "
		" 1   "
		"  1  "
		"   1 ",
	[')'] = 
		" 1   "
		"  1  "
		"   1 "
		"   1 "
		"   1 "
		"   1 "
		"   1 "
		"  1  "
		" 1   ",
	['/'] = 
		"   1 "
		"   1 "
		"   1 "
		"  1  "
		"  1  "
		"  1  "
		" 1   "
		" 1   "
		" 1   ",
	['x'] = 
		"     "
		"     "
		"1   1"
		"1   1"
		" 1 1 "
		"  1  "
		" 1 1 "
		"1   1"
		"1   1",
	['%'] = 
		" 1   "
		"1 1  "
		"1 1 1"
		" 1 1 "
		"  1  "
		" 1 1 "
		"1 1 1"
		"  1 1"
		"   1 ",
	['-'] =
		"     "
		"     "
		"     "
		"     "
		" 111 "
		"     "
		"     "
		"     "
		"     ",
	};
static void blitBitmapText(char* text, int ox, int oy, uint16_t* data, int stride, int width, int height) {
	#define CHAR_WIDTH 5
	#define CHAR_HEIGHT 9
	#define LETTERSPACING 1
	
	int len = strlen(text);
	int w = ((CHAR_WIDTH+LETTERSPACING)*len)-1;
	int h = CHAR_HEIGHT;
	
	if (ox<0) ox = width-w+ox;
	if (oy<0) oy = height-h+oy;
	
	data += oy * stride + ox;
	uint16_t* row = data - stride; // TODO: this will crash and burn if ox,oy==0,0 but is fine as used currently :sweat_smile:
	memset(row-1, 0, (w+2)*2);
	for (int y=0; y<CHAR_HEIGHT; y++) {
		row = data + y * stride;
		memset(row-1, 0, (w+2)*2);
		for (int i=0; i<len; i++) {
			const char* c = bitmap_font[text[i]];
			for (int x=0; x<CHAR_WIDTH; x++) {
				int j = y * CHAR_WIDTH + x;
				if (c[j]=='1') *row = 0xffff;
				row++;
			}
			row += LETTERSPACING;
		}
	}
	row = data + CHAR_HEIGHT * stride;
	memset(row-1, 0, (w+2)*2);
}

///////////////////////////////

static int cpu_ticks = 0;
static int fps_ticks = 0;
static int use_ticks = 0;
static double fps_double = 0;
static double cpu_double = 0;
static double use_double = 0;
static uint32_t sec_start = 0;

#ifdef USES_SWSCALER
	static int fit = 1;
#else
	static int fit = 0;
#endif	

// buffer to convert xrgb8888 to rgb565
static void* buffer = NULL;
static void buffer_dealloc(void) {
	if (!buffer) return;
	free(buffer);
	buffer = NULL;
}
static void buffer_realloc(int w, int h, int p) {
	buffer_dealloc();
	buffer = malloc((w * FIXED_BPP) * h);
	// LOG_info("buffer_realloc(%i,%i,%i)\n", w,h,p);
}
static void buffer_downsample(const void *data, unsigned width, unsigned height, size_t pitch) {
	// from picoarch! https://git.crowdedwood.com/picoarch/tree/video.c#n51
	const uint32_t *input = data;
	uint16_t *output = buffer;
	size_t extra = pitch / sizeof(uint32_t) - width;

	for (int y = 0; y < height; y++) {
		for (int x = 0; x < width; x++) {
			*output =  (*input & 0xF80000) >> 8;
			*output |= (*input & 0xFC00) >> 5;
			*output |= (*input & 0xF8) >> 3;
			input++;
			output++;
		}

		input += extra; // TODO: commenting this out fixes geolith when cropped, it appears to be lying about the pitch...
	}
}

static void selectScaler(int src_w, int src_h, int src_p) {
	LOG_info("selectScaler\n");
	
	if (downsample) buffer_realloc(src_w,src_h,src_p);
	
	int src_x,src_y,dst_x,dst_y,dst_w,dst_h,dst_p,scale;
	double aspect;
	
	int aspect_w = src_w;
	int aspect_h = CEIL_DIV(aspect_w, core.aspect_ratio);
	
	// TODO: make sure this doesn't break fit==1 devices
	if (aspect_h<src_h) {
		aspect_h = src_h;
		aspect_w = aspect_h * core.aspect_ratio;
		aspect_w += aspect_w % 2;
	}

	char scaler_name[16];
	
	src_x = 0;
	src_y = 0;
	dst_x = 0;
	dst_y = 0;

	// unmodified by crop
	renderer.true_w = src_w;
	renderer.true_h = src_h;
	
	// TODO: this is saving non-rgb30 devices from themselves...or rather, me
	int scaling = screen_scaling;
	if (scaling==SCALE_CROPPED && DEVICE_WIDTH==HDMI_WIDTH) {
		scaling = SCALE_NATIVE;
	}
	
	if (scaling==SCALE_NATIVE || scaling==SCALE_CROPPED) {
		// this is the same whether fit or oversized
		scale = MIN(DEVICE_WIDTH/src_w, DEVICE_HEIGHT/src_h);
		if (!scale) {
			sprintf(scaler_name, "forced crop");
			dst_w = DEVICE_WIDTH;
			dst_h = DEVICE_HEIGHT;
			dst_p = DEVICE_PITCH;
			
			int ox = (DEVICE_WIDTH  - src_w) / 2; // may be negative
			int oy = (DEVICE_HEIGHT - src_h) / 2; // may be negative
			
			if (ox<0) src_x = -ox;
			else dst_x = ox;
			
			if (oy<0) src_y = -oy;
			else dst_y = oy;
		}
		// TODO: this is all kinds of messed up
		// TODO: is this blowing up because the smart has to rotate before scaling?
		// TODO: or is it just that I'm trying to cram 4 logical rects into 2 rect arguments
		// TODO: eg. src.size + src.clip + dst.size + dst.clip
		else if (scaling==SCALE_CROPPED) {
			int scale_x = CEIL_DIV(DEVICE_WIDTH, src_w);
			int scale_y = CEIL_DIV(DEVICE_HEIGHT, src_h);
			scale = MIN(scale_x, scale_y);

			sprintf(scaler_name, "cropped");
			dst_w = DEVICE_WIDTH;
			dst_h = DEVICE_HEIGHT;
			dst_p = DEVICE_PITCH;

			int scaled_w = src_w * scale;
			int scaled_h = src_h * scale;

			int ox = (DEVICE_WIDTH  - scaled_w) / 2; // may be negative
			int oy = (DEVICE_HEIGHT - scaled_h) / 2; // may be negative

			if (ox<0) {
				src_x = -ox / scale;
				src_w -= src_x * 2;
			}
			else {
				dst_x = ox;
				// dst_w -= ox * 2;
			}

			if (oy<0) {
				src_y = -oy / scale;
				src_h -= src_y * 2;
			}
			else {
				dst_y = oy;
				// dst_h -= oy * 2;
			}
		}
		else {
			sprintf(scaler_name, "integer");
			int scaled_w = src_w * scale;
			int scaled_h = src_h * scale;
			dst_w = DEVICE_WIDTH;
			dst_h = DEVICE_HEIGHT;
			dst_p = DEVICE_PITCH;
			dst_x = (DEVICE_WIDTH  - scaled_w) / 2; // should always be positive
			dst_y = (DEVICE_HEIGHT - scaled_h) / 2; // should always be positive
		}
	}
	else if (fit) {
		// these both will use a generic nn scaler
		if (scaling==SCALE_FULLSCREEN) {
			sprintf(scaler_name, "full fit");
			dst_w = DEVICE_WIDTH;
			dst_h = DEVICE_HEIGHT;
			dst_p = DEVICE_PITCH;
			scale = -1; // nearest neighbor
		}
		else {
			double scale_f = MIN(((double)DEVICE_WIDTH)/aspect_w, ((double)DEVICE_HEIGHT)/aspect_h);
			LOG_info("scale_f:%f\n", scale_f);
			
			sprintf(scaler_name, "aspect fit");
			dst_w = aspect_w * scale_f;
			dst_h = aspect_h * scale_f;
			dst_p = DEVICE_PITCH;
			dst_x = (DEVICE_WIDTH  - dst_w) / 2;
			dst_y = (DEVICE_HEIGHT - dst_h) / 2;
			scale = (scale_f==1.0 && dst_w==src_w && dst_h==src_h) ? 1 : -1;
		}
	}
	else {
		int scale_x = CEIL_DIV(DEVICE_WIDTH, src_w);
		int scale_y = CEIL_DIV(DEVICE_HEIGHT,src_h);
		
		// odd resolutions (eg. PS1 Rayman: 320x239) is throwing this off, need to snap to eights
		int r = (DEVICE_HEIGHT-src_h)%8;
		if (r && r<8) scale_y -= 1;
		
		scale = MAX(scale_x, scale_y);
		// if (scale>4) scale = 4;
		// if (scale>2) scale = 4; // TODO: restore, requires sanity checking
		
		int scaled_w = src_w * scale;
		int scaled_h = src_h * scale;
		
		if (scaling==SCALE_FULLSCREEN) {
			sprintf(scaler_name, "full%i", scale);
			// type = 'full (oversized)';
			dst_w = scaled_w;
			dst_h = scaled_h;
			dst_p = dst_w * FIXED_BPP;
		}
		else {
			double src_aspect_ratio = ((double)src_w) / src_h;
			// double core_aspect_ratio
			double fixed_aspect_ratio = ((double)DEVICE_WIDTH) / DEVICE_HEIGHT;
			int core_aspect = core.aspect_ratio * 1000;
			int fixed_aspect = fixed_aspect_ratio * 1000;
			
			// still having trouble with FC's 1.306 (13/10? wtf) on 4:3 devices
			// specifically I think it has trouble when src, core, and fixed 
			// ratios don't match
			
			// it handles src and core matching but fixed not, eg. GB and GBA 
			// or core and fixed matching but not src, eg. odd PS resolutions
			
			// we need to transform the src size to core aspect
			// then to fixed aspect
						
			if (core_aspect>fixed_aspect) {
				sprintf(scaler_name, "aspect%iL", scale);
				// letterbox
				// dst_w = scaled_w;
				// dst_h = scaled_w / fixed_aspect_ratio;
				// dst_h += dst_h%2;
				int aspect_h = DEVICE_WIDTH / core.aspect_ratio;
				double aspect_hr = ((double)aspect_h) / DEVICE_HEIGHT;
				dst_w = scaled_w;
				dst_h = scaled_h / aspect_hr;

				dst_y = (dst_h - scaled_h) / 2;
			}
			else if (core_aspect<fixed_aspect) {
				sprintf(scaler_name, "aspect%iP", scale);
				// pillarbox
				// dst_w = scaled_h * fixed_aspect_ratio;
				// dst_w += dst_w%2;
				// dst_h = scaled_h;
				aspect_w = DEVICE_HEIGHT * core.aspect_ratio;
				double aspect_wr = ((double)aspect_w) / DEVICE_WIDTH;
				dst_w = scaled_w / aspect_wr;
				dst_h = scaled_h;
				
				dst_w = (dst_w/8)*8;
				dst_x = (dst_w - scaled_w) / 2;
			}
			else {
				sprintf(scaler_name, "aspect%iM", scale);
				// perfect match
				dst_w = scaled_w;
				dst_h = scaled_h;
			}
			dst_p = dst_w * FIXED_BPP;
		}
	}
	
	// TODO: need to sanity check scale and demands on the buffer
	
	// LOG_info("aspect: %ix%i (%f)\n", aspect_w,aspect_h,core.aspect_ratio);
	
	renderer.src_x = src_x;
	renderer.src_y = src_y;
	renderer.src_w = src_w;
	renderer.src_h = src_h;
	renderer.src_p = src_p;
	renderer.dst_x = dst_x;
	renderer.dst_y = dst_y;
	renderer.dst_w = dst_w;
	renderer.dst_h = dst_h;
	renderer.dst_p = dst_p;
	renderer.scale = scale;
	renderer.aspect = (scaling==SCALE_NATIVE||scaling==SCALE_CROPPED)?0:(scaling==SCALE_FULLSCREEN?-1:core.aspect_ratio);
	LOG_info("aspect: %f\n", renderer.aspect);
	renderer.blit = GFX_getScaler(&renderer);
		
	// LOG_info("coreAR:%0.3f fixedAR:%0.3f srcAR: %0.3f\nname:%s\nfit:%i scale:%i\nsrc_x:%i src_y:%i src_w:%i src_h:%i src_p:%i\ndst_x:%i dst_y:%i dst_w:%i dst_h:%i dst_p:%i\naspect_w:%i aspect_h:%i\n",
	// 	core.aspect_ratio, ((double)DEVICE_WIDTH) / DEVICE_HEIGHT, ((double)src_w) / src_h,
	// 	scaler_name,
	// 	fit,scale,
	// 	src_x,src_y,src_w,src_h,src_p,
	// 	dst_x,dst_y,dst_w,dst_h,dst_p,
	// 	aspect_w,aspect_h
	// );

	if (fit) {
		dst_w = DEVICE_WIDTH;
		dst_h = DEVICE_HEIGHT;
	}
	
	// if (screen->w!=dst_w || screen->h!=dst_w || screen->pitch!=dst_p) {
		screen = GFX_resize(dst_w,dst_h,dst_p);
	// }
}
static void video_refresh_callback_main(const void *data, unsigned width, unsigned height, size_t pitch) {
	// return;
	
	Special_render();
	
	// static int tmp_frameskip = 0;
	// if ((tmp_frameskip++)%2) return;
	
	static uint32_t last_flip_time = 0;
	
	// 10 seems to be the sweet spot that allows 2x in NES and SNES and 8x in GB at 60fps
	// 14 will let GB hit 10x but NES and SNES will drop to 1.5x at 30fps (not sure why)
	// but 10 hurts PS...
	// TODO: 10 was based on rg35xx, probably different results on other supported platforms
	if (fast_forward && SDL_GetTicks()-last_flip_time<10) return;
	
	// FFVII menus 
	// 16: 30/200
	// 15: 30/180
	// 14: 45/180
	// 12: 30/150
	// 10: 30/120 (optimize text off has no effect)
	//  8: 60/210 (with optimize text off)
	// you can squeeze more out of every console by turning prevent tearing off
	// eg. PS@10 60/240
	
	if (!data) return;

	fps_ticks += 1;
	
	if (downsample) pitch /= 2; // everything expects 16 but we're downsampling from 32
	
	// if source has changed size (or forced by dst_p==0)
	// eg. true src + cropped src + fixed dst + cropped dst
	if (renderer.dst_p==0 || width!=renderer.true_w || height!=renderer.true_h) {
		selectScaler(width, height, pitch);
		GFX_clearAll();
	}
	
	// debug
	if (show_debug) {
		int x = 2 + renderer.src_x;
		int y = 2 + renderer.src_y;
		char debug_text[128];
		int scale = renderer.scale;
		if (scale==-1) scale = 1; // nearest neighbor flag
		
		sprintf(debug_text, "%ix%i %ix", renderer.src_w,renderer.src_h, scale);
		blitBitmapText(debug_text,x,y,(uint16_t*)data,pitch/2, width,height);

		sprintf(debug_text, "%i,%i %ix%i", renderer.dst_x,renderer.dst_y, renderer.src_w*scale,renderer.src_h*scale);
		blitBitmapText(debug_text,-x,y,(uint16_t*)data,pitch/2, width,height);
	
		sprintf(debug_text, "%.01f/%.01f %i%%", fps_double, cpu_double, (int)use_double);
		blitBitmapText(debug_text,x,-y,(uint16_t*)data,pitch/2, width,height);
	
		sprintf(debug_text, "%ix%i", renderer.dst_w,renderer.dst_h);
		blitBitmapText(debug_text,-x,-y,(uint16_t*)data,pitch/2, width,height);
	}
	
	if (downsample) {
		buffer_downsample(data,width,height,pitch*2);
		renderer.src = buffer;
	}
	else {
		renderer.src = (void*)data;
	}
	renderer.dst = screen->pixels;
	// LOG_info("video_refresh_callback: %ix%i@%i %ix%i@%i\n",width,height,pitch,screen->w,screen->h,screen->pitch);
	
	GFX_blitRenderer(&renderer);
	
	if (!thread_video) {
		uint64_t flip_from = getMicroseconds();
		GFX_flip(screen);
		uint64_t flip_us = getMicroseconds() - flip_from;
		auto_flip_us += flip_us;
		hw_flip_us += flip_us;
	}
	last_flip_time = SDL_GetTicks();
}
// the frame turned core_rotation quarter turns counter-clockwise (RGB565), so a vertical game stands upright
static const void* rotateFrame(const void* data, unsigned* width, unsigned* height, size_t* pitch) {
	static uint16_t* turned = NULL;
	static size_t turned_size = 0;
	unsigned w = *width, h = *height;
	size_t size = (size_t)w * h * sizeof(uint16_t);
	if (size>turned_size) {
		free(turned);
		turned = malloc(size);
		turned_size = turned ? size : 0;
		if (!turned) return data;
	}
	const uint8_t* src = data;
	int odd = core_rotation & 1;
	unsigned tw = odd ? h : w; // the turned frame's width
	// one loop per turn, so nothing but the copy runs per pixel (every frame of a vertical game comes through here)
	for (unsigned y=0; y<h; y++) {
		const uint16_t* row = (const uint16_t*)(src + y * *pitch);
		if (core_rotation==1) { // 90 counter-clockwise: column y, from the bottom up
			uint16_t* out = turned + (w - 1) * tw + y;
			for (unsigned x=0; x<w; x++, out -= tw) *out = row[x];
		}
		else if (core_rotation==2) { // 180: row h-1-y, backwards
			uint16_t* out = turned + (h - 1 - y) * tw + (w - 1);
			for (unsigned x=0; x<w; x++) *out-- = row[x];
		}
		else { // 270 counter-clockwise (90 clockwise): column h-1-y, from the top down
			uint16_t* out = turned + (h - 1 - y);
			for (unsigned x=0; x<w; x++, out += tw) *out = row[x];
		}
	}
	if (odd) { *width = h; *height = w; }
	*pitch = tw * sizeof(uint16_t);
	return turned;
}
static void video_refresh_callback(const void *data, unsigned width, unsigned height, size_t pitch) {
	if (!data || quit) return;
	if (data==RETRO_HW_FRAME_BUFFER_VALID) { // drawn on the GPU
		hw_frame_w = width;
		hw_frame_h = height;
		// straight to the screen when nothing else needs it: the CPU goes on with the next frame as the GPU finishes this one
		if (!hw_need_pixels && !fast_forward && !show_debug && !core_rotation && renderer.dst_p && width==renderer.true_w && height==renderer.true_h) {
			uint64_t present_from = getMicroseconds();
			if (HW_present(width, height, renderer.aspect)) {
				uint64_t present_us = getMicroseconds() - present_from;
				auto_flip_us += present_us;
				hw_flip_us += present_us;
				hw_direct += 1;
				fps_ticks += 1;
				return;
			}
		}
		// or read back, then on like any frame
		data = HW_readFrame(width, height, &pitch);
		if (!data) return;
	}
	
	if (core_rotation && !(vertical_games==VERTICAL_SIDEWAYS && (core_rotation & 1))) data = rotateFrame(data, &width, &height, &pitch);
	// the cores give the shape it should end up (eg. 3:4 for a vertical game): when the frame shown disagrees (a
	// sideways one fills the screen wide), the aspect ratio turns with it
	if (core_rotation & 1) {
		int tall = height > width * 21 / 20;
		if ((tall && core.aspect_ratio>1) || (!tall && width > height * 21 / 20 && core.aspect_ratio<1)) {
			core.aspect_ratio = 1 / core.aspect_ratio;
			renderer.dst_p = 0;
		}
	}

	if (thread_video) {
		pthread_mutex_lock(&core_mx);
		
		if (backbuffer && (backbuffer->w!=width || backbuffer->h!=height || backbuffer->pitch!=pitch)) {
			free(backbuffer->pixels);
			SDL_FreeSurface(backbuffer);
			backbuffer = NULL;
		}
		if (!backbuffer) {
			uint16_t* pixels = malloc(height*pitch);
			// backbuffer = SDL_CreateRGBSurface(0,width,height,FIXED_DEPTH,RGBA_MASK_565);
			if (pixels) backbuffer = SDL_CreateRGBSurfaceFrom(pixels, width, height, FIXED_DEPTH, pitch, RGBA_MASK_565);
			if (!backbuffer) free(pixels); // out of memory: this frame is skipped, the next tries again
		}
		
		if (backbuffer) {
			memcpy(backbuffer->pixels, data, backbuffer->h*backbuffer->pitch);
			frame_ready = 1;
		}
		
		pthread_cond_signal(&core_rq);
		pthread_mutex_unlock(&core_mx);
	}
	else video_refresh_callback_main(data,width,height,pitch);
	HW_makeCurrent(); // the core's context back (drawing the frame made SDL's renderer's current)
}
// frames going straight to the screen leave nothing in memory: the menu, a save's picture, a held screen want the last one
static void HW_syncFrame(void) {
	if (!HW_active() || !hw_frame_w) return;
	HW_makeCurrent();
	hw_need_pixels = 1;
	video_refresh_callback(RETRO_HW_FRAME_BUFFER_VALID, hw_frame_w, hw_frame_h, 0);
	hw_need_pixels = 0;
}
///////////////////////////////

// NOTE: sound must be disabled for fast forward to work...
static void audio_sample_callback(int16_t left, int16_t right) {
	if (!fast_forward && !rewinding && !quit) SND_batchSamples(&(const SND_Frame){left,right}, 1);
}
static size_t audio_sample_batch_callback(const int16_t *data, size_t frames) { 
	if (!fast_forward && !rewinding && !quit) return SND_batchSamples((const SND_Frame*)data, frames);
	else return frames;
	// return frames;
};

///////////////////////////////////////

void Core_getName(char* in_name, char* out_name) {
	strcpy(out_name, basename(in_name));
	char* tmp = strrchr(out_name, '_');
	if (tmp) tmp[0] = '\0'; // (a core named without "_libretro" keeps its whole name)
}
void Core_open(const char* core_path, const char* tag_name) {
	LOG_info("Core_open\n");
	core.handle = dlopen(core_path, RTLD_LAZY);
	
	if (!core.handle) LOG_error("%s\n", dlerror());
	
	core.init = dlsym(core.handle, "retro_init");
	core.deinit = dlsym(core.handle, "retro_deinit");
	core.get_system_info = dlsym(core.handle, "retro_get_system_info");
	core.get_system_av_info = dlsym(core.handle, "retro_get_system_av_info");
	core.set_controller_port_device = dlsym(core.handle, "retro_set_controller_port_device");
	core.reset = dlsym(core.handle, "retro_reset");
	core.run = dlsym(core.handle, "retro_run");
	core.serialize_size = dlsym(core.handle, "retro_serialize_size");
	core.serialize = dlsym(core.handle, "retro_serialize");
	core.unserialize = dlsym(core.handle, "retro_unserialize");
	core.load_game = dlsym(core.handle, "retro_load_game");
	core.load_game_special = dlsym(core.handle, "retro_load_game_special");
	core.unload_game = dlsym(core.handle, "retro_unload_game");
	core.get_region = dlsym(core.handle, "retro_get_region");
	core.get_memory_data = dlsym(core.handle, "retro_get_memory_data");
	core.get_memory_size = dlsym(core.handle, "retro_get_memory_size");
	
	void (*set_environment_callback)(retro_environment_t);
	void (*set_video_refresh_callback)(retro_video_refresh_t);
	void (*set_audio_sample_callback)(retro_audio_sample_t);
	void (*set_audio_sample_batch_callback)(retro_audio_sample_batch_t);
	void (*set_input_poll_callback)(retro_input_poll_t);
	void (*set_input_state_callback)(retro_input_state_t);
	
	set_environment_callback = dlsym(core.handle, "retro_set_environment");
	set_video_refresh_callback = dlsym(core.handle, "retro_set_video_refresh");
	set_audio_sample_callback = dlsym(core.handle, "retro_set_audio_sample");
	set_audio_sample_batch_callback = dlsym(core.handle, "retro_set_audio_sample_batch");
	set_input_poll_callback = dlsym(core.handle, "retro_set_input_poll");
	set_input_state_callback = dlsym(core.handle, "retro_set_input_state");
	
	struct retro_system_info info = {};
	core.get_system_info(&info);
	
	Core_getName((char*)core_path, (char*)core.name);
	sprintf((char*)core.version, "%s (%s)", info.library_name, info.library_version);
	strcpy((char*)core.tag, tag_name);
	strcpy((char*)core.extensions, info.valid_extensions);
	
	core.need_fullpath = info.need_fullpath;
	
	LOG_info("core: %s version: %s tag: %s (valid_extensions: %s need_fullpath: %i)\n", core.name, core.version, core.tag, info.valid_extensions, info.need_fullpath);
	
	sprintf((char*)core.config_dir, USERDATA_PATH "/%s-%s", core.tag, core.name);
	sprintf((char*)core.states_dir, SHARED_USERDATA_PATH "/%s-%s", core.tag, core.name);
	sprintf((char*)core.saves_dir, SDCARD_PATH "/Saves/%s", core.tag);
	sprintf((char*)core.bios_dir, SDCARD_PATH "/Bios/%s", core.tag);
	
	// (their parents are made by launch.sh: no shell and mkdir -p before every game)
	mkdir((char*)core.config_dir, 0755);
	mkdir((char*)core.states_dir, 0755);

	set_environment_callback(environment_callback);
	set_video_refresh_callback(video_refresh_callback);
	set_audio_sample_callback(audio_sample_callback);
	set_audio_sample_batch_callback(audio_sample_batch_callback);
	set_input_poll_callback(input_poll_callback);
	set_input_state_callback(input_state_callback);
}
void Core_init(void) {
	LOG_info("Core_init\n");
	core.init();
	core.initialized = 1;
}
static int game_loaded = 0; // the core took the game (Core_load)
int Core_load(void) { // 0 when the core turns the game down
	LOG_info("Core_load\n");
	struct retro_game_info game_info;
	game_info.path = game.tmp_path[0]?game.tmp_path:game.path;
	game_info.data = game.data;
	game_info.size = game.size;
	LOG_info("game path: %s (%i)\n", game_info.path, game.size);
	
	if (!core.load_game(&game_info)) {
		LOG_info("the core couldn't load the game\n");
		return 0;
	}
	game_loaded = 1;
	
	SRAM_read();
	RTC_read();
	
	// NOTE: must be called after core.load_game!
	struct retro_system_av_info av_info = {};
	core.get_system_av_info(&av_info);
	core.set_controller_port_device(0, RETRO_DEVICE_JOYPAD); // set a default, may update after loading configs

	core.fps = av_info.timing.fps;
	core.sample_rate = av_info.timing.sample_rate;
	double a = av_info.geometry.aspect_ratio;
	if (a<=0) a = (double)av_info.geometry.base_width / av_info.geometry.base_height;
	core.aspect_ratio = a;
	
	LOG_info("aspect_ratio: %f (%ix%i) fps: %f\n", a, av_info.geometry.base_width,av_info.geometry.base_height, core.fps);

	if (HW_active()) { // a GPU core: its context and framebuffer, now the game's loaded (as libretro has it)
		if (HW_init(av_info.geometry.max_width, av_info.geometry.max_height)) {
			thread_video = 0;
			config.frontend.options[FE_OPT_THREAD].lock = 1; // hidden
		}
	}
	return 1;
}
void Core_reset(void) {
	core.reset();
}
void Core_unload(void) {
	BGM_quit(); // before the audio it mixes into goes
	SND_leave(); // (closed when minarch ends, without the wait)
}
void Core_quit(void) {
	if (core.initialized) {
		if (game_loaded) { // (never over a save with nothing, when the game didn't load)
			SRAM_write();
			RTC_write();
			core.unload_game();
			game_loaded = 0;
		}
		HW_quit(); // a GPU core's context goes after its game (its context_destroy) and before the core
		core.deinit();
		core.initialized = 0;
	}
}
void Core_close(void) {
	if (core.handle) dlclose(core.handle);
}

///////////////////////////////////////

#define MENU_ITEM_COUNT 6
#define MENU_SLOT_COUNT 8

enum {
	ITEM_CONT,
	ITEM_SAVE,
	ITEM_LOAD,
	ITEM_ACHIEVEMENTS, // hidden unless the game has a RetroAchievements set
	ITEM_OPTS,
	ITEM_QUIT,
};

enum {
	STATUS_CONT =  0,
	STATUS_SAVE =  1,
	STATUS_LOAD = 11,
	STATUS_OPTS = 23,
	STATUS_DISC = 24,
	STATUS_QUIT = 30,
	STATUS_RESET= 31,
};

// TODO: I don't love how overloaded this has become
static struct {
	SDL_Surface* bitmap;
	SDL_Surface* overlay;
	char* items[MENU_ITEM_COUNT];
	char* disc_paths[9]; // up to 9 paths, Arc the Lad Collection is 7 discs
	char minui_dir[MAX_PATH];
	char slot_path[MAX_PATH*2];
	char base_path[MAX_PATH];
	char bmp_path[MAX_PATH*2];
	char txt_path[MAX_PATH*2];
	int disc;
	int total_discs;
	int slot;
	int save_exists;
	int preview_exists;
	SDL_Surface* shot; // the game as it looked on screen when the menu opened (border, grid...), NULL if it couldn't be had
} menu = {
	.bitmap = NULL,
	.disc = -1,
	.total_discs = 0,
	.save_exists = 0,
	.preview_exists = 0,
	
	.items = {
		[ITEM_CONT] = "Continue",
		[ITEM_SAVE] = "Save",
		[ITEM_LOAD] = "Load",
		[ITEM_ACHIEVEMENTS] = "Achievements",
		[ITEM_OPTS] = "Options",
		[ITEM_QUIT] = "Quit",
	}
};
static char preview_path[MAX_PATH] = ""; // the save picture already in Menu_loop's preview, so a redraw doesn't read it from the card again


void Menu_init(void) {
	menu.overlay = SDL_CreateRGBSurface(SDL_SWSURFACE,DEVICE_WIDTH,DEVICE_HEIGHT,FIXED_DEPTH,RGBA_MASK_AUTO);
	SDLX_SetAlpha(menu.overlay, SDL_SRCALPHA, 0xB8); // dark enough that the menu reads clearly over busy games
	SDL_FillRect(menu.overlay, NULL, 0);
	
	char emu_name[256];
	getEmuName(game.path, emu_name);
	snprintf(menu.minui_dir, sizeof(menu.minui_dir), SHARED_USERDATA_PATH "/.minui/%s", emu_name);
	mkdir(menu.minui_dir, 0755);

	snprintf(menu.slot_path, sizeof(menu.slot_path), "%s/%s.txt", menu.minui_dir, game.name);
	
	if (simple_mode) menu.items[ITEM_OPTS] = "Reset";
	
	if (game.m3u_path[0]) {
		char* tmp;
		snprintf(menu.base_path, sizeof(menu.base_path), "%s", game.m3u_path);
		tmp = strrchr(menu.base_path, '/') + 1;
		tmp[0] = '\0';
		
		//read m3u file
		FILE* file = fopen(game.m3u_path, "r");
		if (file) {
			char line[MAX_PATH];
			// (disc_paths holds 9: a longer playlist's other discs can't be picked here)
			while (menu.total_discs<9 && fgets(line,sizeof(line),file)!=NULL) {
				normalizeNewline(line);
				trimTrailingNewlines(line);
				if (strlen(line)==0) continue; // skip empty lines
		
				char disc_path[MAX_PATH*2];
				snprintf(disc_path, sizeof(disc_path), "%s%s", menu.base_path, line);
				
				// found a valid disc path
				if (exists(disc_path)) {
					menu.disc_paths[menu.total_discs] = strdup(disc_path);
					// matched our current disc
					if (exactMatch(disc_path, game.path)) {
						menu.disc = menu.total_discs;
					}
					menu.total_discs += 1;
				}
			}
			fclose(file);
		}
	}
}
void Menu_quit(void) {
	SDL_FreeSurface(menu.overlay);
}
///////////////////////////////

// play time: only counts while the game is running (not menus, sleep, or loading)
static struct {
	char path[MAX_PATH]; // without SDCARD_PATH, m3u for multi-disc games (matches recents)
	PlayTime saved; // as of launch, with this launch's session already counted
	int session_base; // seconds already in this session from an earlier launch within the hour
	uint32_t session_ms;
	uint32_t unsaved_ms;
	uint32_t last_tick;
} play;

static void Play_init(void) {
	char* path = game.m3u_path[0] ? game.m3u_path : game.path;
	strcpy(play.path, path + strlen(SDCARD_PATH));
	getPlayTime(play.path, &play.saved);
	
	// relaunching within an hour of the last play continues that session instead of starting a new one
	int now = time(NULL);
	int since = now - play.saved.last_played;
	int continuing = play.saved.sessions>0 && play.saved.last_played>0 && since>=0 && since<PLAYTIME_SESSION_GAP;
	if (continuing) play.session_base = play.saved.last_session;
	else {
		play.saved.sessions += 1;
		play.session_base = 0;
	}
	
	play.session_ms = 0;
	play.unsaved_ms = 0;
	play.last_tick = SDL_GetTicks();
}
static int Play_getTotal(void) {
	return play.saved.seconds + play.session_ms / 1000;
}
static int Play_getSession(void) {
	return play.session_base + play.session_ms / 1000;
}
static void Play_save(void) {
	if (!play.path[0]) return;
	PlayTime current = play.saved;
	current.seconds = Play_getTotal();
	current.last_played = time(NULL);
	current.last_session = Play_getSession();
	setPlayTime(play.path, &current);
	play.unsaved_ms = 0;
}
static void Play_tick(void) { // once per main loop iteration
	uint32_t now = SDL_GetTicks();
	uint32_t delta = now - play.last_tick;
	play.last_tick = now;
	if (delta<500) { // longer gaps were menus, sleep, or loading
		play.session_ms += delta;
		play.unsaved_ms += delta;
	}
	if (play.unsaved_ms>=60000) Play_save(); // so a dead battery loses at most a minute
}

// the saves made as the menu opens (in-game save, clock, play time) run on a thread so the menu shows at once;
// the game is stopped meanwhile, and anything that runs it or saves again first waits for them
static pthread_t menu_saves_thread;
static int menu_saves_running = 0;
static void* Menu_savesThread(void* arg) {
	SRAM_write();
	RTC_write();
	Play_save();
	return NULL;
}
static void Menu_startSaves(void) {
	if (pthread_create(&menu_saves_thread, NULL, Menu_savesThread, NULL)==0) menu_saves_running = 1;
	else Menu_savesThread(NULL);
}
static void Menu_waitForSaves(void) {
	if (!menu_saves_running) return;
	pthread_join(menu_saves_thread, NULL);
	menu_saves_running = 0;
}
void Menu_beforeSleep(void) {
	LOG_info("RTC sleep: epoch=%lld TZ=%s synced=%i\n", (long long)time(NULL),
		getenv("TZ") ? getenv("TZ") : "(system)", exists(CLOCK_SET_PATH));
	Menu_waitForSaves();
	// LOG_info("beforeSleep\n");
	Play_save();
	SRAM_write();
	RTC_write();
	State_autosave();
	putFile(AUTO_RESUME_PATH, game.path + strlen(SDCARD_PATH));
	PWR_setCPUSpeed(CPU_SPEED_MENU);
}
void Menu_afterSleep(void) {
	LOG_info("RTC wake: epoch=%lld TZ=%s synced=%i\n", (long long)time(NULL),
		getenv("TZ") ? getenv("TZ") : "(system)", exists(CLOCK_SET_PATH));
	// LOG_info("beforeSleep\n");
	unlink(AUTO_RESUME_PATH);
	setOverclock(overclock);
}

typedef struct MenuList MenuList;
typedef struct MenuItem MenuItem;
enum {
	MENU_CALLBACK_NOP,
	MENU_CALLBACK_EXIT,
	MENU_CALLBACK_NEXT_ITEM,
};
typedef int (*MenuList_callback_t)(MenuList* list, int i);
typedef struct MenuItem {
	char* name;
	char* desc;
	char** values;
	char* key; // optional, used by options
	int id; // optional, used by bindings
	int value;
	MenuList* submenu;
	MenuList_callback_t on_confirm;
	MenuList_callback_t on_change;
} MenuItem;

enum {
	MENU_LIST, // eg. save and main menu
	MENU_VAR, // eg. frontend
	MENU_FIXED, // eg. emulator
	MENU_INPUT, // eg. renders like but MENU_VAR but handles input differently
};
typedef struct MenuList {
	int type;
	int max_width; // cached on first draw
	char* title; // its header, beside the battery (a submenu without one takes the name it was opened from)
	char* desc;
	MenuItem* items;
	MenuList_callback_t on_confirm;
	MenuList_callback_t on_change;
} MenuList;

static int Menu_message(char* message, char** pairs) {
	GFX_setMode(MODE_MAIN);
	int dirty = 1;
	while (1) {
		GFX_startFrame();
		PAD_poll();

		if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B)) {
			SFX_play(SFX_BACK);
			break;
		}
		
		static int show_setting = 0;
		PWR_update(&dirty, &show_setting, Menu_beforeSleep, Menu_afterSleep);
		
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.medium, message, screen, &(SDL_Rect){0,SCALE1(PADDING),screen->w,screen->h-SCALE1(PILL_SIZE+PADDING)});
			GFX_blitButtonGroup(pairs, 0, screen, 1);
			GFX_blitSettingOnly(screen, show_setting); // (the volume or brightness bar, while it's changed)
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
		
		hdmimon();
	}
	GFX_setMode(MODE_MENU);
	return MENU_CALLBACK_NOP; // TODO: this should probably be an arg
}

// an option's whole description, in the small font since some run to a dozen lines
static int Menu_detail(char* text) {
	GFX_setMode(MODE_MAIN);
	int dirty = 1;
	while (1) {
		GFX_startFrame();
		PAD_poll();

		if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B)) {
			SFX_play(SFX_BACK);
			break;
		}
		
		static int show_setting = 0;
		PWR_update(&dirty, &show_setting, Menu_beforeSleep, Menu_afterSleep);
		
		if (dirty) {
			GFX_clear(screen);
			int w,h;
			int leading = SCALE1(16);
			GFX_sizeText(font.small, text, leading, &w,&h);
			int area = screen->h - SCALE1(PILL_SIZE+PADDING*2); // above the button
			GFX_blitText(font.small, text, leading, COLOR_WHITE, screen, &(SDL_Rect){
				0, SCALE1(PADDING) + (area - h) / 2, screen->w, h
			});
			GFX_blitButtonGroup((char*[]){ "B","BACK", NULL }, 0, screen, 1);
			GFX_blitSettingOnly(screen, show_setting); // (the volume or brightness bar, while it's changed)
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
		
		hdmimon();
	}
	GFX_setMode(MODE_MENU);
	return MENU_CALLBACK_NOP;
}

static int Menu_options(MenuList* list);

static int MenuList_freeItems(MenuList* list, int i) {
	// TODO: what calls this? do menu's register for needing it? then call it on quit for each?
	if (list->items) free(list->items);
	return MENU_CALLBACK_NOP;
}

static int OptionFrontend_optionChanged(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	Config_syncFrontend(item->key, item->value);
	return MENU_CALLBACK_NOP;
}
static MenuList OptionFrontend_menu = {
	.type = MENU_VAR,
	.title = "Frontend Options",
	.on_change = OptionFrontend_optionChanged,
	.items = NULL,
};
static int OptionFrontend_openMenu(MenuList* list, int i) {
	if (OptionFrontend_menu.items==NULL) {
		// TODO: where do I free this? I guess I don't :sweat_smile:
		if (!config.frontend.enabled_count) {
			int enabled_count = 0;
			for (int i=0; i<config.frontend.count; i++) {
				if (!config.frontend.options[i].lock) enabled_count += 1;
			}
			config.frontend.enabled_count = enabled_count;
			config.frontend.enabled_options = calloc(enabled_count+1, sizeof(Option*));
			int j = 0;
			for (int i=0; i<config.frontend.count; i++) {
				Option* item = &config.frontend.options[i];
				if (item->lock) continue;
				config.frontend.enabled_options[j] = item;
				j += 1;
			}
		}

		OptionFrontend_menu.items = calloc(config.frontend.enabled_count+1, sizeof(MenuItem));
		for (int j=0; j<config.frontend.enabled_count; j++) {
			Option* option = config.frontend.enabled_options[j];
			MenuItem* item = &OptionFrontend_menu.items[j];
			item->key = option->key;
			item->name = option->name;
			item->desc = option->desc;
			item->value = option->value;
			item->values = option->labels;
		}
	}
	else {
		// update values
		for (int j=0; j<config.frontend.enabled_count; j++) {
			Option* option = config.frontend.enabled_options[j];
			MenuItem* item = &OptionFrontend_menu.items[j];
			item->value = option->value;
		}
	}
	
	Menu_options(&OptionFrontend_menu);
	return MENU_CALLBACK_NOP;
}

static int OptionEmulator_optionChanged(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	Option* option = OptionList_getOption(&config.core, item->key);
	LOG_info("%s (%s) changed from `%s` (%s) to `%s` (%s)\n", item->name, item->key, 
		item->values[option->value], option->values[option->value], 
		item->values[item->value], option->values[item->value]
	);
	OptionList_setOptionRawValue(&config.core, item->key, item->value);
	return MENU_CALLBACK_NOP;
}
static int OptionEmulator_optionDetail(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	Option* option = OptionList_getOption(&config.core, item->key);
	if (option->full) return Menu_detail(option->full);
	else return MENU_CALLBACK_NOP;
}
static MenuList OptionEmulator_menu = {
	.type = MENU_FIXED,
	.title = "Emulator Options",
	.on_confirm = OptionEmulator_optionDetail, // TODO: this needs pagination to be truly useful
	.on_change = OptionEmulator_optionChanged,
	.items = NULL,
};
static int OptionEmulator_openMenu(MenuList* list, int i) {
	if (OptionEmulator_menu.items==NULL) {
		// TODO: where do I free this? I guess I don't :sweat_smile:
		if (!config.core.enabled_count) {
			int enabled_count = 0;
			for (int i=0; i<config.core.count; i++) {
				if (!config.core.options[i].lock && !isCoreRumbleLevel(config.core.options[i].key)) enabled_count += 1;
			}
			config.core.enabled_count = enabled_count;
			config.core.enabled_options = calloc(enabled_count+1, sizeof(Option*));
			int j = 0;
			for (int i=0; i<config.core.count; i++) {
				Option* item = &config.core.options[i];
				if (item->lock || isCoreRumbleLevel(item->key)) continue;
				config.core.enabled_options[j] = item;
				j += 1;
			}
		}
		
		OptionEmulator_menu.items = calloc(config.core.enabled_count+1, sizeof(MenuItem));
		for (int j=0; j<config.core.enabled_count; j++) {
			Option* option = config.core.enabled_options[j];
			MenuItem* item = &OptionEmulator_menu.items[j];
			item->key = option->key;
			item->name = option->name;
			item->desc = option->desc;
			item->value = option->value;
			item->values = option->labels;
		}
	}
	else {
		// update values
		for (int j=0; j<config.core.enabled_count; j++) {
			Option* option = config.core.enabled_options[j];
			MenuItem* item = &OptionEmulator_menu.items[j];
			item->value = option->value;
		}
	}
	
	if (OptionEmulator_menu.items[0].name) { // TODO: why doesn't this just use (enabled_)count?
		Menu_options(&OptionEmulator_menu);
	}
	else {
		Menu_message("This core has no options.", (char*[]){ "B","BACK", NULL });
	}
	
	return MENU_CALLBACK_NOP;
}

int OptionControls_bind(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	if (item->values!=button_labels) {
		// LOG_info("changed gamepad_type\n");
		return MENU_CALLBACK_NOP;
	}
	
	ButtonMapping* button = &config.controls[item->id];
	
	int bound = 0;
	while (!bound) {
		GFX_startFrame();
		PAD_poll();
		
		// NOTE: off by one because of the initial NONE value
		for (int id=0; id<=LOCAL_BUTTON_COUNT; id++) {
			if (PAD_justPressed(1 << (id-1))) {
				item->value = id;
				button->local = id - 1;
				if (PAD_isPressed(BTN_MENU)) {
					item->value += LOCAL_BUTTON_COUNT;
					button->mod = 1;
				}
				else {
					button->mod = 0;
				}
				bound = 1;
				break;
			}
		}
		GFX_sync();
		hdmimon();
	}
	return MENU_CALLBACK_NEXT_ITEM;
}
static int OptionControls_unbind(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	if (item->values!=button_labels) return MENU_CALLBACK_NOP;
	
	ButtonMapping* button = &config.controls[item->id];
	button->local = -1;
	button->mod = 0;
	return MENU_CALLBACK_NOP;
}
static int OptionControls_optionChanged(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	if (item->values!=gamepad_labels) return MENU_CALLBACK_NOP;

	if (has_custom_controllers) {
		gamepad_type = item->value;
		int device = strtol(gamepad_values[item->value], NULL, 0);
		core.set_controller_port_device(0, device);
	}
	return MENU_CALLBACK_NOP;
}
static MenuList OptionControls_menu = {
	.type = MENU_INPUT,
	.title = "Controls",
	.desc = "Press A to set and X to clear."
		"\nSupports single button and MENU+button." // TODO: not supported on nano because POWER doubles as MENU
	,
	.on_confirm = OptionControls_bind,
	.on_change = OptionControls_unbind,
	.items = NULL
};
static int OptionControls_openMenu(MenuList* list, int i) {
	LOG_info("OptionControls_openMenu\n");

	if (OptionControls_menu.items==NULL) {
		
		// TODO: where do I free this?
		OptionControls_menu.items = calloc(RETRO_BUTTON_COUNT+1+has_custom_controllers, sizeof(MenuItem));
		int k = 0;
		
		if (has_custom_controllers) {
			MenuItem* item = &OptionControls_menu.items[k++];
			item->name = "Controller";
			item->desc = "Select the type of controller.";
			item->value = gamepad_type;
			item->values = gamepad_labels;
			item->on_change = OptionControls_optionChanged;
		}
		
		for (int j=0; config.controls[j].name; j++) {
			ButtonMapping* button = &config.controls[j];
			if (button->ignore) continue;
			
			LOG_info("\t%s (%i:%i)\n", button->name, button->local, button->retro);
			
			MenuItem* item = &OptionControls_menu.items[k++];
			item->id = j;
			item->name = button->name;
			item->desc = NULL;
			item->value = button->local + 1;
			if (button->mod) item->value += LOCAL_BUTTON_COUNT;
			item->values = button_labels;
		}
	}
	else {
		// update values
		int k = 0;
		
		if (has_custom_controllers) {
			MenuItem* item = &OptionControls_menu.items[k++];
			item->value = gamepad_type;
		}
		
		for (int j=0; config.controls[j].name; j++) {
			ButtonMapping* button = &config.controls[j];
			if (button->ignore) continue;
			
			MenuItem* item = &OptionControls_menu.items[k++];
			item->value = button->local + 1;
			if (button->mod) item->value += LOCAL_BUTTON_COUNT;
		}
	}
	Menu_options(&OptionControls_menu);
	return MENU_CALLBACK_NOP;
}

static int OptionShortcuts_bind(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	ButtonMapping* button = &config.shortcuts[item->id];
	int bound = 0;
	while (!bound) {
		GFX_startFrame();
		PAD_poll();
		
		// NOTE: off by one because of the initial NONE value
		for (int id=0; id<=LOCAL_BUTTON_COUNT; id++) {
			if (PAD_justPressed(1 << (id-1))) {
				item->value = id;
				button->local = id - 1;
				if (PAD_isPressed(BTN_MENU)) {
					item->value += LOCAL_BUTTON_COUNT;
					button->mod = 1;
				}
				else {
					button->mod = 0;
				}
				bound = 1;
				break;
			}
		}
		GFX_sync();
		hdmimon();
	}
	return MENU_CALLBACK_NEXT_ITEM;
}
static int OptionShortcuts_unbind(MenuList* list, int i) {
	MenuItem* item = &list->items[i];
	ButtonMapping* button = &config.shortcuts[item->id];
	button->local = -1;
	button->mod = 0;
	return MENU_CALLBACK_NOP;
}
static MenuList OptionShortcuts_menu = {
	.type = MENU_INPUT,
	.title = "Shortcuts",
	.desc = "Press A to set and X to clear." 
		"\nSupports single button and MENU+button." // TODO: not supported on nano because POWER doubles as MENU
	,
	.on_confirm = OptionShortcuts_bind,
	.on_change = OptionShortcuts_unbind,
	.items = NULL
};
static char* getSaveDesc(void) {
	switch (config.loaded) {
		case CONFIG_NONE:		return "Using defaults."; break;
		case CONFIG_CONSOLE:	return "Using console config."; break;
		case CONFIG_GAME:		return "Using game config."; break;
	}
	return NULL;
}
static int OptionShortcuts_openMenu(MenuList* list, int i) {
	if (OptionShortcuts_menu.items==NULL) {
		// TODO: where do I free this? I guess I don't :sweat_smile:
		OptionShortcuts_menu.items = calloc(SHORTCUT_COUNT+1, sizeof(MenuItem));
		for (int j=0; config.shortcuts[j].name; j++) {
			ButtonMapping* button = &config.shortcuts[j];
			MenuItem* item = &OptionShortcuts_menu.items[j];
			item->id = j;
			item->name = button->name;
			item->desc = NULL;
			item->value = button->local + 1;
			if (button->mod) item->value += LOCAL_BUTTON_COUNT;
			item->values = button_labels;
		}
	}
	else {
		// update values
		for (int j=0; config.shortcuts[j].name; j++) {
			ButtonMapping* button = &config.shortcuts[j];
			MenuItem* item = &OptionShortcuts_menu.items[j];
			item->value = button->local + 1;
			if (button->mod) item->value += LOCAL_BUTTON_COUNT;
		}
	}
	Menu_options(&OptionShortcuts_menu);
	return MENU_CALLBACK_NOP;
}

static void OptionSaveChanges_updateDesc(void);
static int OptionSaveChanges_onConfirm(MenuList* list, int i) {
	char* message;
	switch (i) {
		case 0: {
			Config_write(CONFIG_WRITE_ALL);
			message = "Saved for console.";
			break;
		}
		case 1: {
			Config_write(CONFIG_WRITE_GAME);
			message = "Saved for game.";
			break;
		}
		default: {
			Config_restore();
			if (config.loaded) message = "Restored console defaults.";
			else message = "Restored defaults.";
			break;
		}
	}
	Menu_message(message, (char*[]){ "A","OKAY", NULL });
	OptionSaveChanges_updateDesc();
	return MENU_CALLBACK_EXIT;
}
static MenuList OptionSaveChanges_menu = {
	.type = MENU_LIST,
	.title = "Save Changes",
	.on_confirm = OptionSaveChanges_onConfirm,
	.items = (MenuItem[]){
		{"Save for console"},
		{"Save for game"},
		{"Restore defaults"},
		{NULL},
	}
};
static int OptionSaveChanges_openMenu(MenuList* list, int i) {
	OptionSaveChanges_updateDesc();
	OptionSaveChanges_menu.desc = getSaveDesc();
	Menu_options(&OptionSaveChanges_menu);
	return MENU_CALLBACK_NOP;
}

static int OptionQuicksave_onConfirm(MenuList* list, int i) {
	Menu_beforeSleep();
	PWR_powerOff();
}

static MenuList options_menu = {
	.type = MENU_LIST,
	.title = "Options",
	.items = (MenuItem[]) {
		{"Frontend", "MinUI (" BUILD_DATE " " BUILD_HASH ")",.on_confirm=OptionFrontend_openMenu},
		{"Emulator",.on_confirm=OptionEmulator_openMenu},
		{"Controls",.on_confirm=OptionControls_openMenu},
		{"Shortcuts",.on_confirm=OptionShortcuts_openMenu}, 
		{"Save Changes",.on_confirm=OptionSaveChanges_openMenu},
		{NULL},
		{NULL},
		{NULL},
	}
};

static void OptionSaveChanges_updateDesc(void) {
	options_menu.items[4].desc = getSaveDesc();
}

#define OPTION_PADDING 8

static int Menu_options(MenuList* list) {
	MenuItem* items = list->items;
	int type = list->type;

	int dirty = 1;
	int show_options = 1;
	int show_settings = 0;
	int await_input = 0;
	
	// dependent on option list offset top and bottom, eg. the gray triangles
	int max_visible_options = (screen->h - ((SCALE1(PADDING + PILL_SIZE) * 2) + SCALE1(BUTTON_SIZE))) / SCALE1(BUTTON_SIZE); // 7 for 480, 10 for 720
	
	int count;
	for (count=0; items[count].name; count++);
	int selected = 0;
	int start = 0;
	int end = MIN(count,max_visible_options);
	int visible_rows = end;
	
	OptionSaveChanges_updateDesc();
	
	int defer_menu = false;
	while (show_options) {
		if (await_input) {
			defer_menu = true;
			list->on_confirm(list, selected);
			
			selected += 1;
			if (selected>=count) {
				selected = 0;
				start = 0;
				end = visible_rows;
			}
			else if (selected>=end) {
				start += 1;
				end += 1;
			}
			dirty = 1;
			await_input = false;
		}
		
		GFX_startFrame();
		PAD_poll();
		
		if (PAD_justRepeated(BTN_UP)) {
			selected -= 1;
			if (selected<0) {
				selected = count - 1;
				start = MAX(0,count - max_visible_options);
				end = count;
			}
			else if (selected<start) {
				start -= 1;
				end -= 1;
			}
			dirty = 1;
			SFX_play(SFX_TICK);
		}
		else if (PAD_justRepeated(BTN_DOWN)) {
			selected += 1;
			if (selected>=count) {
				selected = 0;
				start = 0;
				end = visible_rows;
			}
			else if (selected>=end) {
				start += 1;
				end += 1;
			}
			dirty = 1;
			SFX_play(SFX_TICK);
		}
		else {
			MenuItem* item = &items[selected];
			if (item->values && item->values!=button_labels) { // not an input binding
				if (PAD_justRepeated(BTN_LEFT)) {
					if (item->value>0) item->value -= 1;
					else {
						int j;
						for (j=0; item->values[j]; j++);
						item->value = j - 1;
					}
				
					if (item->on_change) item->on_change(list, selected);
					else if (list->on_change) list->on_change(list, selected);
				
					dirty = 1;
					SFX_play(SFX_TICK);
				}
				else if (PAD_justRepeated(BTN_RIGHT)) {
					if (item->values[item->value+1]) item->value += 1;
					else item->value = 0;
				
					if (item->on_change) item->on_change(list, selected);
					else if (list->on_change) list->on_change(list, selected);
				
					dirty = 1;
					SFX_play(SFX_TICK);
				}
			}
		}
		
		// uint32_t now = SDL_GetTicks();
		if (PAD_justPressed(BTN_B)) { // || PAD_tappedMenu(now)
			show_options = 0;
			SFX_play(SFX_BACK);
		}
		else if (PAD_justPressed(BTN_A)) {
			MenuItem* item = &items[selected];
			SFX_play(SFX_CONFIRM);
			int result = MENU_CALLBACK_NOP;
			if (item->on_confirm) result = item->on_confirm(list, selected); // item-specific action, eg. Save for all games
			else if (item->submenu) { // drill down, eg. main options menu
				if (!item->submenu->title) item->submenu->title = item->name;
				result = Menu_options(item->submenu);
			}
			// TODO: is there a way to defer on_confirm for MENU_INPUT so we can clear the currently set value to indicate it is awaiting input? 
			// eg. set a flag to call on_confirm at the beginning of the next frame?
			else if (list->on_confirm) {
				if (item->values==button_labels) await_input = 1; // button binding
				else result = list->on_confirm(list, selected); // list-specific action, eg. show item detail view or input binding
			}
			if (result==MENU_CALLBACK_EXIT) show_options = 0;
			else {
				if (result==MENU_CALLBACK_NEXT_ITEM) {
					// copied from PAD_justRepeated(BTN_DOWN) above
					selected += 1;
					if (selected>=count) {
						selected = 0;
						start = 0;
						end = visible_rows;
					}
					else if (selected>=end) {
						start += 1;
						end += 1;
					}
				}
				dirty = 1;
			}
		}
		else if (type==MENU_INPUT) {
			if (PAD_justPressed(BTN_X)) {
				MenuItem* item = &items[selected];
				item->value = 0;
				SFX_play(SFX_BACK); // cleared
				
				if (item->on_change) item->on_change(list, selected);
				else if (list->on_change) list->on_change(list, selected);
				
				// copied from PAD_justRepeated(BTN_DOWN) above
				selected += 1;
				if (selected>=count) {
					selected = 0;
					start = 0;
					end = visible_rows;
				}
				else if (selected>=end) {
					start += 1;
					end += 1;
				}
				dirty = 1;
			}
		}
		
		if (!defer_menu) PWR_update(&dirty, &show_settings, Menu_beforeSleep, Menu_afterSleep);
		
		if (defer_menu && PAD_justReleased(BTN_MENU)) defer_menu = false;
		
		if (dirty) {
			GFX_clear(screen);
			int header_scrolls = GFX_blitHeader(screen, list->title, GFX_blitHardwareGroup(screen, show_settings));
			
			char* desc = NULL;
			SDL_Surface* text;

			if (type==MENU_LIST) {
				int mw = list->max_width;
				if (!mw) {
					// get the width of the widest item
					for (int i=0; i<count; i++) {
						MenuItem* item = &items[i];
						int w = 0;
						TTF_SizeUTF8(font.small, item->name, &w, NULL);
						w += SCALE1(OPTION_PADDING*2);
						if (w>mw) mw = w;
					}
					// cache the result
					list->max_width = mw = MIN(mw, screen->w - SCALE1(PADDING *2));
				}
				
				int ox = (screen->w - mw) / 2;
				int oy = SCALE1(PADDING + PILL_SIZE);
				int selected_row = selected - start;
				for (int i=start,j=0; i<end; i++,j++) {
					MenuItem* item = &items[i];
					SDL_Color text_color = COLOR_WHITE;

					// int ox = (screen->w - w) / 2; // if we're centering these (but I don't think we should after seeing it)
					if (j==selected_row) {
						// move out of conditional if centering
						int w = 0;
						TTF_SizeUTF8(font.small, item->name, &w, NULL);
						w += SCALE1(OPTION_PADDING*2);
						
						GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){
							ox,
							oy+SCALE1(j*BUTTON_SIZE),
							w,
							SCALE1(BUTTON_SIZE)
						});
						text_color = COLOR_BLACK;
						
						if (item->desc) desc = item->desc;
					}
					text = TTF_RenderUTF8_Blended(font.small, item->name, text_color);
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
						ox+SCALE1(OPTION_PADDING),
						oy+SCALE1((j*BUTTON_SIZE)+1)
					});
					SDL_FreeSurface(text);
				}
			}
			else if (type==MENU_FIXED) {
				// NOTE: no need to calculate max width
				int mw = screen->w - SCALE1(PADDING*2);
				// int lw,rw;
				// lw = rw = mw / 2;
				int ox,oy;
				ox = oy = SCALE1(PADDING);
				oy += SCALE1(PILL_SIZE);
				
				int selected_row = selected - start;
				for (int i=start,j=0; i<end; i++,j++) {
					MenuItem* item = &items[i];
					SDL_Color text_color = COLOR_WHITE;

					if (j==selected_row) {
						// gray pill
						GFX_blitPill(ASSET_OPTION, screen, &(SDL_Rect){
							ox,
							oy+SCALE1(j*BUTTON_SIZE),
							mw,
							SCALE1(BUTTON_SIZE)
						});
					}
					
					if (item->value>=0) {
						text = TTF_RenderUTF8_Blended(font.tiny, item->values[item->value], COLOR_WHITE); // always white
						SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
							ox + mw - text->w - SCALE1(OPTION_PADDING),
							oy+SCALE1((j*BUTTON_SIZE)+3)
						});
						SDL_FreeSurface(text);
					}
					
					// TODO: blit a black pill on unselected rows (to cover longer item->values?) or truncate longer item->values?
					if (j==selected_row) {
						// white pill
						int w = 0;
						TTF_SizeUTF8(font.small, item->name, &w, NULL);
						w += SCALE1(OPTION_PADDING*2);
						GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){
							ox,
							oy+SCALE1(j*BUTTON_SIZE),
							w,
							SCALE1(BUTTON_SIZE)
						});
						text_color = COLOR_BLACK;
						
						if (item->desc) desc = item->desc;
					}
					text = TTF_RenderUTF8_Blended(font.small, item->name, text_color);
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
						ox+SCALE1(OPTION_PADDING),
						oy+SCALE1((j*BUTTON_SIZE)+1)
					});
					SDL_FreeSurface(text);
				}
			}
			else if (type==MENU_VAR || type==MENU_INPUT) {
				int mw = list->max_width;
				if (!mw) {
					// get the width of the widest row
					int mrw = 0;
					for (int i=0; i<count; i++) {
						MenuItem* item = &items[i];
						int w = 0;
						int lw = 0;
						int rw = 0;
						TTF_SizeUTF8(font.small, item->name, &lw, NULL);
						
						// every value list in an input table is the same
						// so only calculate rw for the first item...
						if (!mrw || type!=MENU_INPUT) {
							for (int j=0; item->values[j]; j++) {
								TTF_SizeUTF8(font.tiny, item->values[j], &rw, NULL);
								if (lw+rw>w) w = lw+rw;
								if (rw>mrw) mrw = rw;
							}
						}
						else {
							w = lw + mrw;
						}
						w += SCALE1(OPTION_PADDING*4);
						if (w>mw) mw = w;
					}
					fflush(stdout);
					// cache the result
					list->max_width = mw = MIN(mw, screen->w - SCALE1(PADDING *2));
				}
				
				int ox = (screen->w - mw) / 2;
				int oy = SCALE1(PADDING + PILL_SIZE);
				int selected_row = selected - start;
				for (int i=start,j=0; i<end; i++,j++) {
					MenuItem* item = &items[i];
					SDL_Color text_color = COLOR_WHITE;

					// a name too long to sit beside its value (only when the row is already screen wide) is shortened
					char name[256];
					snprintf(name, sizeof(name), "%s", item->name);
					if (type==MENU_VAR && item->value>=0 && mw>=screen->w - SCALE1(PADDING*2)) {
						int vw;
						TTF_SizeUTF8(font.tiny, item->values[item->value], &vw, NULL);
						GFX_truncateText(font.small, item->name, name, mw - vw - SCALE1(OPTION_PADDING*4), 0);
					}

					if (j==selected_row) {
						// gray pill
						GFX_blitPill(ASSET_OPTION, screen, &(SDL_Rect){
							ox,
							oy+SCALE1(j*BUTTON_SIZE),
							mw,
							SCALE1(BUTTON_SIZE)
						});
						
						// white pill
						int w = 0;
						TTF_SizeUTF8(font.small, name, &w, NULL);
						w += SCALE1(OPTION_PADDING*2);
						GFX_blitPill(ASSET_BUTTON, screen, &(SDL_Rect){
							ox,
							oy+SCALE1(j*BUTTON_SIZE),
							w,
							SCALE1(BUTTON_SIZE)
						});
						text_color = COLOR_BLACK;
						
						if (item->desc) desc = item->desc;
					}
					text = TTF_RenderUTF8_Blended(font.small, name, text_color);
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
						ox+SCALE1(OPTION_PADDING),
						oy+SCALE1((j*BUTTON_SIZE)+1)
					});
					SDL_FreeSurface(text);
					
					if (await_input && j==selected_row) {
						// buh
					}
					else if (item->value>=0) {
						text = TTF_RenderUTF8_Blended(font.tiny, item->values[item->value], COLOR_WHITE); // always white
						SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
							ox + mw - text->w - SCALE1(OPTION_PADDING),
							oy+SCALE1((j*BUTTON_SIZE)+3)
						});
						SDL_FreeSurface(text);
					}
				}
			}
			
			if (count>max_visible_options) {
				#define SCROLL_WIDTH 24
				#define SCROLL_HEIGHT 4
				int ox = (screen->w - SCALE1(SCROLL_WIDTH))/2;
				int oy = SCALE1((PILL_SIZE - SCROLL_HEIGHT) / 2);
				if (start>0) GFX_blitAsset(ASSET_SCROLL_UP,   NULL, screen, &(SDL_Rect){ox, SCALE1(PADDING) + oy});
				if (end<count) GFX_blitAsset(ASSET_SCROLL_DOWN, NULL, screen, &(SDL_Rect){ox, screen->h - SCALE1(PADDING + PILL_SIZE + BUTTON_SIZE) + oy});
			}
			
			if (!desc && list->desc) desc = list->desc;
			
			if (desc) {
				int w,h;
				GFX_sizeText(font.tiny, desc, SCALE1(12), &w,&h);
				int y = screen->h - SCALE1(PADDING) - h;
				// three lines reach up to the scroll arrow: sit lower (into the bottom padding) to clear it
				int below_arrow = screen->h - SCALE1(PADDING + PILL_SIZE + BUTTON_SIZE) + SCALE1((PILL_SIZE - SCROLL_HEIGHT) / 2 + SCROLL_HEIGHT + 2);
				if (y<below_arrow) y = below_arrow;
				if (y+h>screen->h) y = screen->h - h;
				GFX_blitText(font.tiny, desc, SCALE1(12), COLOR_WHITE, screen, &(SDL_Rect){
					(screen->w - w) / 2,
					y,
					w,h
				});
			}
			
			GFX_flip(screen);
			dirty = header_scrolls; // (a long title keeps scrolling)
		}
		else GFX_sync();
		hdmimon();
	}
	
	// GFX_clearAll();
	// GFX_flip(screen);
	
	return 0;
}

static void Menu_scale(SDL_Surface* src, SDL_Surface* dst) {
	if (!src || !src->pixels) return; // (the menu opened before the game's first frame)
	// LOG_info("Menu_scale src: %ix%i dst: %ix%i\n", src->w,src->h,dst->w,dst->h);
	
	uint16_t* s = src->pixels;
	uint16_t* d = dst->pixels;
	
	int sw = src->w;
	int sh = src->h;
	int sp = src->pitch / FIXED_BPP;
	
	int dw = dst->w;
	int dh = dst->h;
	int dp = dst->pitch / FIXED_BPP;
	
	int rx = 0;
	int ry = 0;
	int rw = dw;
	int rh = dh;
	
	int scaling = screen_scaling;
	if (scaling==SCALE_CROPPED && DEVICE_WIDTH==HDMI_WIDTH) {
		scaling = SCALE_NATIVE;
	}
	if (scaling==SCALE_NATIVE) {
		// LOG_info("native\n");
		
		rx = renderer.dst_x;
		ry = renderer.dst_y;
		rw = renderer.src_w;
		rh = renderer.src_h;
		if (renderer.scale) {
			// LOG_info("scale: %i\n", renderer.scale);
			rw *= renderer.scale;
			rh *= renderer.scale;
		}
		else {
			// LOG_info("forced crop\n"); // eg. fc on nano, vb on smart
			rw -= renderer.src_x * 2;
			rh -= renderer.src_y * 2;
			sw = rw;
			sh = rh;
		}
		
		if (dw==DEVICE_WIDTH/2) {
			// LOG_info("halve\n");
			rx /= 2;
			ry /= 2;
			rw /= 2;
			rh /= 2;
		}
	}
	else if (scaling==SCALE_CROPPED) {
		// LOG_info("cropped\n");
		sw -= renderer.src_x * 2;
		sh -= renderer.src_y * 2;

		rx = renderer.dst_x;
		ry = renderer.dst_y;
		rw = sw * renderer.scale;
		rh = sh * renderer.scale;
		
		if (dw==DEVICE_WIDTH/2) {
			// LOG_info("halve\n");
			rx /= 2;
			ry /= 2;
			rw /= 2;
			rh /= 2;
		}
	}
	
	if (scaling==SCALE_ASPECT || rw>dw || rh>dh) {
		// LOG_info("aspect\n");
		double fixed_aspect_ratio = ((double)DEVICE_WIDTH) / DEVICE_HEIGHT;
		int core_aspect = core.aspect_ratio * 1000;
		int fixed_aspect = fixed_aspect_ratio * 1000;
		
		if (core_aspect>fixed_aspect) {
			// LOG_info("letterbox\n");
			rw = dw;
			rh = rw / core.aspect_ratio;
			rh += rh%2;
		}
		else if (core_aspect<fixed_aspect) {
			// LOG_info("pillarbox\n");
			rh = dh;
			rw = rh * core.aspect_ratio;
			rw += rw%2;
			rw = (rw/8)*8; // probably necessary here since we're not scaling by an integer
		}
		else {
			// LOG_info("perfect match\n");
			rw = dw;
			rh = dh;
		}
		
		rx = (dw - rw) / 2;
		ry = (dh - rh) / 2;
	}
	
	// LOG_info("Menu_scale (r): %i,%i %ix%i\n",rx,ry,rw,rh);
	// LOG_info("offset: %i,%i\n", renderer.src_x, renderer.src_y);

	// dumb nearest neighbor scaling
	int mx = (sw << 16) / rw;
	int my = (sh << 16) / rh;
	int ox = (renderer.src_x << 16);
	int sx = ox;
	int sy = (renderer.src_y << 16);
	int lr = -1;
	int sr = 0;
	int dr = ry * dp;
	int cp = dp * FIXED_BPP;
	
	// LOG_info("Menu_scale (s): %i,%i %ix%i\n",sx,sy,sw,sh);
	// LOG_info("mx:%i my:%i sx>>16:%i sy>>16:%i\n",mx,my,((sx+mx) >> 16),((sy+my) >> 16));

	for (int dy=0; dy<rh; dy++) {
		sx = ox;
		sr = (sy >> 16) * sp;
		if (sr==lr) {
			memcpy(d+dr,d+dr-dp,cp);
		}
		else {
	        for (int dx=0; dx<rw; dx++) {
	            d[dr + rx + dx] = s[sr + (sx >> 16)];
				sx += mx;
	        }
		}
		lr = sr;
		sy += my;
		dr += dp;
    }
	
	// LOG_info("successful\n");
}

static void Menu_initState(void) {
	if (exists(menu.slot_path)) menu.slot = getInt(menu.slot_path);
	if (menu.slot==8) menu.slot = 0;
	
	menu.save_exists = 0;
	menu.preview_exists = 0;
}
static void Menu_updateState(void) {
	// LOG_info("Menu_updateState\n");

	int last_slot = state_slot;
	state_slot = menu.slot;

	char save_path[MAX_PATH*2];
	State_getPath(save_path);

	state_slot = last_slot;

	snprintf(menu.bmp_path, sizeof(menu.bmp_path), "%s/%s.%d.bmp", menu.minui_dir, game.name, menu.slot);
	snprintf(menu.txt_path, sizeof(menu.txt_path), "%s/%s.%d.txt", menu.minui_dir, game.name, menu.slot);
	
	menu.save_exists = exists(save_path);
	menu.preview_exists = menu.save_exists && exists(menu.bmp_path);

	// LOG_info("save_path: %s (%i)\n", save_path, menu.save_exists);
	// LOG_info("bmp_path: %s txt_path: %s (%i)\n", menu.bmp_path, menu.txt_path, menu.preview_exists);
}
// notes which disc a save was made on, next to it, like Menu_saveState does for the visible slots
static void State_writeDisc(int slot) {
	if (!menu.total_discs) return;
	char txt_path[MAX_PATH*2];
	snprintf(txt_path, sizeof(txt_path), "%s/%s.%d.txt", menu.minui_dir, game.name, slot);
	char* disc = game.path; // the disc that's actually running
	if (prefixMatch(menu.base_path, disc)) disc += strlen(menu.base_path);
	putFile(txt_path, disc);
}

// a save's picture. A capture of the screen (border, grid...) is halved, as big as it's ever shown (the slot preview
// and the game switcher), and written as a 16 bit BMP straight from memory: a sixth of the 24 bit full size one
// SDL_SaveBMP would write, which made saving slow. The game's own frame (when there's no capture) is saved as before
static void saveShot(SDL_Surface* shot, const char* path) {
	if (shot->w!=DEVICE_WIDTH || shot->h!=DEVICE_HEIGHT || shot->format->BitsPerPixel!=16) {
		SDL_SaveBMP(shot, path);
		return;
	}
	int w = shot->w / 2, h = shot->h / 2;
	uint16_t* half = malloc(w * h * sizeof(uint16_t));
	if (!half) return;
	for (int y=0; y<h; y++) {
		uint16_t* a = (uint16_t*)((uint8_t*)shot->pixels + (y*2) * shot->pitch);
		uint16_t* b = (uint16_t*)((uint8_t*)shot->pixels + (y*2+1) * shot->pitch);
		uint16_t* out = half + y * w;
		for (int x=0; x<w; x++) { // the average of each 2x2, so grid lines blend instead of flickering in and out
			uint32_t p0 = a[x*2], p1 = a[x*2+1], p2 = b[x*2], p3 = b[x*2+1];
			uint32_t r = ((p0>>11) + (p1>>11) + (p2>>11) + (p3>>11) + 2) >> 2;
			uint32_t g = (((p0>>5)&0x3F) + ((p1>>5)&0x3F) + ((p2>>5)&0x3F) + ((p3>>5)&0x3F) + 2) >> 2;
			uint32_t bl = ((p0&0x1F) + (p1&0x1F) + (p2&0x1F) + (p3&0x1F) + 2) >> 2;
			out[x] = (r << 11) | (g << 5) | bl;
		}
	}
	FILE* file = fopen(path, "wb");
	if (file) {
		uint32_t size = w * h * 2;
		uint8_t header[66] = { 'B','M' };
		#define PUT32(at, v) do { uint32_t _v = (v); header[at] = _v; header[at+1] = _v>>8; header[at+2] = _v>>16; header[at+3] = _v>>24; } while (0)
		PUT32(2, sizeof(header) + size); // file size
		PUT32(10, sizeof(header)); // where the pixels start
		PUT32(14, 40); // BITMAPINFOHEADER
		PUT32(18, w);
		PUT32(22, -h); // top-down
		header[26] = 1; // planes
		header[28] = 16; // bits per pixel
		PUT32(30, 3); // BI_BITFIELDS
		PUT32(34, size);
		PUT32(54, 0xF800); PUT32(58, 0x07E0); PUT32(62, 0x001F); // RGB565
		#undef PUT32
		fwrite(header, 1, sizeof(header), file);
		fwrite(half, 1, size, file);
		fclose(file);
	}
	free(half);
}

// the game's path as the launcher and the game switcher know it (the m3u for multi-disc games)
static char* Game_switcherPath(void) {
	char* path = game.m3u_path[0] ? game.m3u_path : game.path;
	return prefixMatch(SDCARD_PATH, path) ? path + strlen(SDCARD_PATH) : path;
}
// a quick save with a screenshot into the hidden resume slot, then back to the launcher's game switcher
static SDL_Surface* pending_shot = NULL; // captured on the main thread for a save finished on Busy_run's
static void Switcher_save(void) {
	uint32_t started = SDL_GetTicks();
	State_autosave();
	uint32_t saved = SDL_GetTicks();

	char bmp_path[MAX_PATH*2];
	snprintf(bmp_path, sizeof(bmp_path), "%s/%s.%d.bmp", menu.minui_dir, game.name, AUTO_RESUME_SLOT);
	SDL_Surface* bitmap = pending_shot; // as it looks, or the game's own frame
	if (!bitmap) bitmap = SDL_CreateRGBSurfaceFrom(renderer.src, renderer.true_w, renderer.true_h, FIXED_DEPTH, renderer.src_p, RGBA_MASK_565);
	saveShot(bitmap, bmp_path);
	preview_path[0] = '\0';
	SDL_FreeSurface(bitmap);
	pending_shot = NULL;
	LOG_info("switcher save: state %ums, picture %ums\n", saved-started, SDL_GetTicks()-saved);
}
static void Busy_run(void (*work)(void), int in_game);
static void Switcher_saveAndQuit(void) {
	HW_syncFrame();
	pending_shot = GFX_captureScreen();
	Busy_run(Switcher_save, 1);

	Switcher_add(Game_switcherPath()); // so there's a way back (does nothing when it's already there or full)
	putFile(SWITCHER_OPEN_PATH, "1");
	quit = 1;
}

static void Menu_saveState(void) {
	// LOG_info("Menu_saveState\n");

	Menu_updateState();
	
	if (menu.total_discs) {
		char* disc_path = menu.disc_paths[menu.disc];
		putFile(menu.txt_path, disc_path + strlen(menu.base_path));
	}
	
	// the picture: the game as it looked on screen (border, grid...), or its own frame when that can't be had
	uint32_t started = SDL_GetTicks();
	SDL_Surface* bitmap = menu.bitmap ? (menu.shot ? menu.shot : menu.bitmap) : pending_shot; // (captured by Menu_saveStateNow)
	if (!bitmap) bitmap = SDL_CreateRGBSurfaceFrom(renderer.src, renderer.true_w, renderer.true_h, FIXED_DEPTH, renderer.src_p, RGBA_MASK_565);
	saveShot(bitmap, menu.bmp_path);
	preview_path[0] = '\0'; // the slot's picture changed
	uint32_t pictured = SDL_GetTicks();
	
	// LOG_info("%s %ix%i\n", menu.bmp_path, bitmap->w,bitmap->h);
	
	if (bitmap!=menu.bitmap && bitmap!=menu.shot) SDL_FreeSurface(bitmap);
	pending_shot = NULL;
	
	state_slot = menu.slot;
	putInt(menu.slot_path, menu.slot);
	State_write();
	LOG_info("save: picture %ums, state %ums\n", pictured-started, SDL_GetTicks()-pictured);
}

// work that can take a moment (saving) runs on a thread while this one shows it's busy: a pill with a spinning ring,
// over the menu, or over the game's last frame when it's held mid-game. Nothing shows when it's done quickly
#define BUSY_AFTER_MS 120
#define BUSY_STEP_MS 90 // the ring moves on a dot
static volatile int busy_done = 0;
static void* Busy_thread(void* work) {
	((void (*)(void))work)();
	busy_done = 1;
	return NULL;
}
static void Busy_blit(SDL_Surface* dst, int step) {
	SDL_Surface* text = TTF_RenderUTF8_Blended(font.large, "Saving", COLOR_WHITE);
	if (!text) return;
	int ring = SCALE1(16);
	int pw = SCALE1(BUTTON_PADDING) + ring + SCALE1(8) + text->w + SCALE1(BUTTON_PADDING+4);
	int ph = SCALE1(PILL_SIZE);
	SDL_Rect box = { (dst->w - pw) / 2, (dst->h - ph) / 2, pw, ph };
	// the pill, a row at a time in dst's own format (the asset's middle is a screen color, see-through on the game's overlay)
	Uint8 br, bg, bb;
	SDL_GetRGB(RGB_DARK_GRAY, screen->format, &br, &bg, &bb);
	Uint32 fill = SDL_MapRGBA(dst->format, br, bg, bb, 255);
	double r = ph / 2.0;
	for (int py=0; py<ph; py++) {
		double dy = py + 0.5 - r;
		int inset = (int)(r - sqrt(r*r - dy*dy) + 0.5);
		SDL_FillRect(dst, &(SDL_Rect){ box.x + inset, box.y + py, pw - inset*2, 1 }, fill);
	}
	// eight dots, the bright one going round and the ones behind it dimming
	int cx = box.x + SCALE1(BUTTON_PADDING) + ring/2;
	int cy = box.y + ph/2;
	int dot = SCALE1(3);
	for (int i=0; i<8; i++) {
		double angle = i * M_PI / 4 - M_PI / 2;
		int x = cx + cos(angle) * (ring/2 - dot/2) - dot/2;
		int y = cy + sin(angle) * (ring/2 - dot/2) - dot/2;
		int age = (step - i + 8) % 8;
		int level = age<5 ? 255 - age * 50 : 40; // 0-255 of white over the pill
		Uint32 color = SDL_MapRGB(dst->format, br + (255-br)*level/255, bg + (255-bg)*level/255, bb + (255-bb)*level/255);
		SDL_FillRect(dst, &(SDL_Rect){ x, y, dot, dot }, color);
	}
	SDL_BlitSurface(text, NULL, dst, &(SDL_Rect){ cx + ring/2 + SCALE1(8), box.y + (ph - text->h) / 2 });
	SDL_FreeSurface(text);
}
static void Busy_run(void (*work)(void), int in_game) {
	pthread_t thread;
	busy_done = 0;
	if (thread_video || pthread_create(&thread, NULL, Busy_thread, work)!=0) { // (the screen belongs to the core's thread then)
		work();
		return;
	}
	uint32_t started = SDL_GetTicks();
	SDL_Surface* under = NULL; // the menu as it was
	SDL_Surface* overlay = NULL; // over the game
	int drawn_step = -1;
	while (!busy_done) {
		SDL_Delay(10);
		uint32_t t = SDL_GetTicks() - started;
		int step = t / BUSY_STEP_MS;
		if (t<BUSY_AFTER_MS || busy_done || step==drawn_step) continue;
		drawn_step = step;
		if (in_game) {
			if (!overlay) overlay = SDL_CreateRGBSurfaceWithFormat(0, DEVICE_WIDTH, DEVICE_HEIGHT, 32, SDL_PIXELFORMAT_ARGB8888);
			if (!overlay) continue;
			SDL_FillRect(overlay, NULL, 0);
			Busy_blit(overlay, step);
			GFX_setNotification(overlay);
			GFX_setNotificationAlpha(255);
			GFX_presentLastFrame();
		}
		else {
			if (!under) under = SDL_ConvertSurface(screen, screen->format, 0);
			if (!under) continue;
			SDL_BlitSurface(under, NULL, screen, NULL);
			Busy_blit(screen, step);
			GFX_flip(screen);
		}
	}
	pthread_join(thread, NULL);
	if (overlay) {
		GFX_setNotification(NULL);
		SDL_FreeSurface(overlay);
	}
	if (under) {
		SDL_BlitSurface(under, NULL, screen, NULL);
		SDL_FreeSurface(under);
	}
}
// saving from a shortcut mid-game: the picture is taken here, the rest is done while the spinner shows
static void Menu_saveStateNow(void) {
	HW_syncFrame();
	if (!menu.bitmap) pending_shot = GFX_captureScreen();
	Busy_run(Menu_saveState, !menu.bitmap);
}
static void Menu_loadState(void) {
	// LOG_info("Menu_loadState\n");

	Menu_updateState();
	
	if (menu.save_exists) {
		if (menu.total_discs) {
			char slot_disc_name[MAX_PATH];
			getFile(menu.txt_path, slot_disc_name, sizeof(slot_disc_name));
		
			char slot_disc_path[MAX_PATH*2];
			if (slot_disc_name[0]=='/') snprintf(slot_disc_path, sizeof(slot_disc_path), "%s", slot_disc_name);
			else snprintf(slot_disc_path, sizeof(slot_disc_path), "%s%s", menu.base_path, slot_disc_name);
		
			char* disc_path = menu.disc_paths[menu.disc];
			if (!exactMatch(slot_disc_path, disc_path)) {
				Game_changeDisc(slot_disc_path);
			}
		}
	
		state_slot = menu.slot;
		putInt(menu.slot_path, menu.slot);
		State_read();
	}
}

static void getAlias(char* path, char* alias) { // alias is MAX_PATH
	// LOG_info("alias path: %s\n", path);
	char* tmp;
	char map_path[MAX_PATH];
	snprintf(map_path, sizeof(map_path), "%s", path);
	tmp = strrchr(map_path, '/');
	if (tmp) {
		tmp += 1;
		strcpy(tmp, "map.txt");
		// LOG_info("map_path: %s\n", map_path);
	}
	char* file_name = strrchr(path,'/');
	if (file_name) file_name += 1;
	// LOG_info("file_name: %s\n", file_name);
	
	if (exists(map_path)) {
		FILE* file = fopen(map_path, "r");
		if (file) {
			char line[MAX_PATH];
			while (fgets(line,sizeof(line),file)!=NULL) {
				normalizeNewline(line);
				trimTrailingNewlines(line);
				if (strlen(line)==0) continue; // skip empty lines
			
				tmp = strchr(line,'\t');
				if (tmp) {
					tmp[0] = '\0';
					char* key = line;
					char* value = tmp+1;
					if (exactMatch(file_name,key)) {
						snprintf(alias, MAX_PATH, "%s", value);
						break;
					}
				}
			}
			fclose(file);
		}
	}
}

#define MENU_ROW_SIZE 25 // a bit smaller than PILL_SIZE so every item fits between the title and the button hints

// GFX_blitPill only works at the pill asset's own height, so the shorter menu pills draw their round ends here
static void Menu_blitPill(uint32_t color, SDL_Surface* dst, SDL_Rect* rect) {
	int h = rect->h;
	int r = h / 2;
	Uint8 cr,cg,cb;
	SDL_GetRGB(color, dst->format, &cr,&cg,&cb);
	SDL_Surface* ends = SDL_CreateRGBSurface(0, h,h, 32, 0x00FF0000,0x0000FF00,0x000000FF,0xFF000000);
	if (!ends) return;
	float c = h / 2.0f;
	for (int y=0; y<h; y++) {
		Uint32* row = (Uint32*)((Uint8*)ends->pixels + y * ends->pitch);
		for (int x=0; x<h; x++) {
			int inside = 0; // 4x4 samples per pixel for smooth edges
			for (int sy=0; sy<4; sy++) {
				for (int sx=0; sx<4; sx++) {
					float dx = x + (sx + 0.5f) / 4 - c;
					float dy = y + (sy + 0.5f) / 4 - c;
					if (dx*dx + dy*dy <= c*c) inside += 1;
				}
			}
			row[x] = SDL_MapRGBA(ends->format, cr,cg,cb, inside * 255 / 16);
		}
	}
	int w = rect->w > h ? rect->w - h : 0; // not MAX(): it has no outer parens
	SDL_BlitSurface(ends, &(SDL_Rect){0,0,r,h}, dst, &(SDL_Rect){rect->x,rect->y});
	if (w>0) SDL_FillRect(dst, &(SDL_Rect){rect->x+r,rect->y,w,h}, color);
	SDL_BlitSurface(ends, &(SDL_Rect){r,0,h-r,h}, dst, &(SDL_Rect){rect->x+r+w,rect->y});
	SDL_FreeSurface(ends);
}

#define MENU_MESSAGE_FADE_MS 150
// the game's picture behind the menu, darkened once (as menu.overlay would have it, black at 0xB8) instead of the
// overlay blended over all of it in software at every redraw
#define MENU_DIM_KEEP 71 // 255 - 0xB8
static void Menu_dim(SDL_Surface* s) {
	if (s->format->BytesPerPixel!=2) { SDL_BlitSurface(menu.overlay, NULL, s, NULL); return; }
	for (int y=0; y<s->h; y++) {
		uint16_t* p = (uint16_t*)((uint8_t*)s->pixels + y * s->pitch);
		for (int x=0; x<s->w; x++) {
			uint32_t c = p[x];
			uint32_t r = ((c>>11) * MENU_DIM_KEEP) >> 8;
			uint32_t g = (((c>>5)&63) * MENU_DIM_KEEP) >> 8;
			uint32_t b = ((c&31) * MENU_DIM_KEEP) >> 8;
			p[x] = (uint16_t)((r<<11) | (g<<5) | b);
		}
	}
}
static void Menu_loop(void) {
	uint32_t opened_at = SDL_GetTicks();
	GFX_clearSettingOverGame(); // the menu draws its own
	HW_syncFrame(); // (it opens on the game's picture)
	char* menu_message = NULL; // a short confirmation over the menu, eg. after pinning to the game switcher
	uint32_t menu_message_until = 0;
	int in_switcher = -1; // looked up when first drawn
	menu.bitmap = SDL_CreateRGBSurfaceFrom(renderer.src, renderer.true_w, renderer.true_h, FIXED_DEPTH, renderer.src_p, RGBA_MASK_565);
	// LOG_info("Menu_loop:menu.bitmap %ix%i\n", menu.bitmap->w,menu.bitmap->h);
	
	SDL_Surface* backing = SDL_CreateRGBSurface(SDL_SWSURFACE,DEVICE_WIDTH,DEVICE_HEIGHT,FIXED_DEPTH,RGBA_MASK_565); 
	menu.shot = GFX_captureScreen(); // before anything resizes the screen (and the game's texture with it)
	uint32_t captured_at = SDL_GetTicks();
	if (menu.shot && menu.shot->w==backing->w && menu.shot->h==backing->h) SDL_BlitSurface(menu.shot, NULL, backing, NULL);
	else {
		if (menu.shot) SDL_FreeSurface(menu.shot);
		menu.shot = NULL;
		Menu_scale(menu.bitmap, backing);
	}
	Menu_dim(backing);
	uint32_t dimmed_at = SDL_GetTicks();
	int first_frame = 1;
	
	int restore_w = screen->w;
	int restore_h = screen->h;
	int restore_p = screen->pitch;
	if (restore_w!=DEVICE_WIDTH || restore_h!=DEVICE_HEIGHT) {
		screen = GFX_resize(DEVICE_WIDTH,DEVICE_HEIGHT,DEVICE_PITCH);
	}
	
	Menu_startSaves();
	BGM_start(); // the menu music, on its own low priority thread (fades in, or picks up where it was)
	PWR_warn(0);
	if (!HAS_POWER_BUTTON) PWR_enableSleep();
	GFX_setVsync(VSYNC_STRICT);
	GFX_setEffect(EFFECT_NONE);
	
	int rumble_strength = VIB_getStrength();
	VIB_setStrength(0);
	
	PWR_enableAutosleep();
	PAD_reset();
	
	// if (!HAS_POWER_BUTTON && !HAS_POWEROFF_BUTTON) {
	// 	MenuItem* item = &options_menu.items[5];
	// 	item->name = "Quicksave";
	// 	item->desc = "Automatically resume current state next power on.";
	// 	item->on_confirm = OptionQuicksave_onConfirm;
	// }
	
	// path and string things
	char* tmp;
	char rom_name[MAX_PATH]; // without extension or cruft
	getDisplayName(game.name, rom_name);
	getAlias(game.path, rom_name);
	
	int rom_disc = -1;
	char disc_name[16];
	if (menu.total_discs) {
		rom_disc = menu.disc;
		sprintf(disc_name, "Disc %i", menu.disc+1);
	}
		
	int selected = 0; // resets every launch
	int hidden_item = RA_hasAchievements() ? -1 : ITEM_ACHIEVEMENTS;
	int item_count = MENU_ITEM_COUNT - (hidden_item!=-1);
	Menu_initState();
	
	int status = STATUS_CONT; // TODO: no longer used?
	int show_setting = 0;
	int dirty = 1;
	int title_scrolls = 0, title_width = 0;
	int ignore_menu = 0;
	int menu_start = 0;
	
	SDL_Surface* preview = SDL_CreateRGBSurface(SDL_SWSURFACE,DEVICE_WIDTH/2,DEVICE_HEIGHT/2,FIXED_DEPTH,RGBA_MASK_565);
	preview_path[0] = '\0';
	uint32_t setup_at = SDL_GetTicks();
	
	while (show_menu) {
		GFX_startFrame();
		uint32_t now = SDL_GetTicks();

		PAD_poll();
		if (menu_message_until && now>=menu_message_until) {
			menu_message_until = 0;
			dirty = 1;
		}
		else if (menu_message_until && menu_message_until-now<MENU_MESSAGE_FADE_MS) dirty = 1; // fading out
		
		if (PAD_justPressed(BTN_UP)) {
			selected -= 1;
			if (selected<0) selected += MENU_ITEM_COUNT;
			if (selected==hidden_item) selected -= 1;
			dirty = 1;
			SFX_play(SFX_TICK);
		}
		else if (PAD_justPressed(BTN_DOWN)) {
			selected += 1;
			if (selected==hidden_item) selected += 1;
			if (selected>=MENU_ITEM_COUNT) selected -= MENU_ITEM_COUNT;
			dirty = 1;
			SFX_play(SFX_TICK);
		}
		else if (PAD_justPressed(BTN_LEFT)) {
			if (menu.total_discs>1 && selected==ITEM_CONT) {
				menu.disc -= 1;
				if (menu.disc<0) menu.disc += menu.total_discs;
				dirty = 1;
				sprintf(disc_name, "Disc %i", menu.disc+1);
				SFX_play(SFX_TICK);
			}
			else if (selected==ITEM_SAVE || selected==ITEM_LOAD) {
				menu.slot -= 1;
				if (menu.slot<0) menu.slot += MENU_SLOT_COUNT;
				dirty = 1;
				SFX_play(SFX_TICK);
			}
		}
		else if (PAD_justPressed(BTN_RIGHT)) {
			if (menu.total_discs>1 && selected==ITEM_CONT) {
				menu.disc += 1;
				if (menu.disc==menu.total_discs) menu.disc -= menu.total_discs;
				dirty = 1;
				sprintf(disc_name, "Disc %i", menu.disc+1);
				SFX_play(SFX_TICK);
			}
			else if (selected==ITEM_SAVE || selected==ITEM_LOAD) {
				menu.slot += 1;
				if (menu.slot>=MENU_SLOT_COUNT) menu.slot -= MENU_SLOT_COUNT;
				dirty = 1;
				SFX_play(SFX_TICK);
			}
		}
		
		if (dirty && (selected==ITEM_SAVE || selected==ITEM_LOAD)) {
			Menu_updateState();
		}
		
		if (PAD_justPressed(BTN_B) || (BTN_WAKE!=BTN_MENU && PAD_tappedMenu(now))) {
			status = STATUS_CONT;
			show_menu = 0;
			SFX_play(SFX_BACK);
		}
		else if (PAD_justPressed(BTN_X)) {
			SFX_play(SFX_CONFIRM);
			// pins (or unpins) this game in the game switcher
			char* path = Game_switcherPath();
			if (Switcher_has(path)) {
				Switcher_remove(path);
				menu_message = "Unpinned from game switcher";
			}
			else if (Switcher_add(path)==-1) menu_message = "Game switcher is full (10)";
			else menu_message = "Pinned to game switcher";
			menu_message_until = now + 1500;
			in_switcher = -1;
			dirty = 1;
		}
		else if (PAD_justPressed(BTN_A) && selected==ITEM_LOAD && !menu.save_exists) {
			// an empty slot: nothing to load, so the menu stays (it says "Empty Slot")
		}
		else if (PAD_justPressed(BTN_A)) {
			Menu_waitForSaves(); // everything here can run the game or save again
			SFX_play(SFX_CONFIRM);
			switch(selected) {
				case ITEM_CONT:
				if (menu.total_discs && rom_disc!=menu.disc) {
						status = STATUS_DISC;
						char* disc_path = menu.disc_paths[menu.disc];
						Game_changeDisc(disc_path);
					}
					else {
						status = STATUS_CONT;
					}
					show_menu = 0;
				break;
				
				case ITEM_SAVE: {
					Menu_saveStateNow();
					status = STATUS_SAVE;
					show_menu = 0;
				}
				break;
				case ITEM_LOAD: {
					Menu_loadState();
					status = STATUS_LOAD;
					show_menu = 0;
				}
				break;
				case ITEM_ACHIEVEMENTS:
					RA_showAchievements(screen, Menu_beforeSleep, Menu_afterSleep);
					dirty = 1;
				break;
				case ITEM_OPTS: {
					if (simple_mode) {
						core.reset();
						Rewind_reset();
						status = STATUS_RESET;
						show_menu = 0;
					}
					else {
						int old_scaling = screen_scaling;
						int old_effect = screen_effect;
						int old_border = screen_border;
						Menu_options(&options_menu);
						if ((screen_effect!=old_effect || screen_border!=old_border) && menu.shot) {
							// the picture from when the menu opened no longer looks like the game will
							SDL_FreeSurface(menu.shot);
							menu.shot = NULL;
							SDL_FillRect(backing, NULL, 0);
							Menu_scale(menu.bitmap, backing);
							Menu_dim(backing);
						}
						if (screen_scaling!=old_scaling) {
							if (menu.shot) SDL_FreeSurface(menu.shot);
							menu.shot = NULL;
							selectScaler(renderer.true_w,renderer.true_h,renderer.src_p);
						
							restore_w = screen->w;
							restore_h = screen->h;
							restore_p = screen->pitch;
							screen = GFX_resize(DEVICE_WIDTH,DEVICE_HEIGHT,DEVICE_PITCH);
						
							SDL_FillRect(backing, NULL, 0);
							Menu_scale(menu.bitmap, backing);
							Menu_dim(backing);
						}
						dirty = 1;
					}
				}
				break;
				case ITEM_QUIT:
					status = STATUS_QUIT;
					show_menu = 0;
					quit = 1; // TODO: tmp?
				break;
			}
			if (!show_menu) break;
		}

		PWR_update(&dirty, &show_setting, Menu_beforeSleep, Menu_afterSleep);
		
		if (dirty) {
			GFX_clear(screen);
			
			SDL_BlitSurface(backing, NULL, screen, NULL); // (already darkened)

			int ox, oy;
			int ow = GFX_blitHardwareGroup(screen, show_setting);
			int max_width = screen->w - SCALE1(PADDING * 2 + BUTTON_MARGIN) - ow; // a gap before the status pill
			
			title_scrolls = GFX_blitTitle(screen, rom_name, max_width);
			title_width = max_width;
			SDL_Surface* text;
			
			if (show_setting && !GetHDMI()) GFX_blitHardwareHints(screen, show_setting);
			else {
				if (in_switcher==-1) in_switcher = Switcher_has(Game_switcherPath());
				GFX_blitButtonGroup((char*[]){ BTN_SLEEP==BTN_POWER?"POWER":"MENU","SLEEP", "X",in_switcher ? "UNPIN" : "PIN", NULL }, 0, screen, 0);
			}
			GFX_blitButtonGroup((char*[]){ "B","BACK", "A","OKAY", NULL }, 1, screen, 1);
			
			// list
			int text_oy = (SCALE1(MENU_ROW_SIZE) - TTF_FontHeight(font.medium)) / 2;
			oy = (((DEVICE_HEIGHT / FIXED_SCALE) - PADDING * 2) - (item_count * MENU_ROW_SIZE)) / 2;
			for (int i=0, r=0; i<MENU_ITEM_COUNT; i++) {
				if (i==hidden_item) continue;
				char* item = menu.items[i];
				SDL_Color text_color = COLOR_WHITE;
				
				if (i==selected) {
					// disc change
					if (menu.total_discs>1 && i==ITEM_CONT) {				
						Menu_blitPill(RGB_DARK_GRAY, screen, &(SDL_Rect){
							SCALE1(PADDING),
							SCALE1(oy + PADDING),
							screen->w - SCALE1(PADDING * 2),
							SCALE1(MENU_ROW_SIZE)
						});
						text = GFX_renderCached(font.medium, disc_name, COLOR_WHITE); // (cached: a scrolling title redraws every frame)
						if (text) SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
							screen->w - SCALE1(PADDING + BUTTON_PADDING) - text->w,
							SCALE1(oy + PADDING) + text_oy
						});
					}
					
					TTF_SizeUTF8(font.medium, item, &ow, NULL);
					ow += SCALE1(BUTTON_PADDING*2);
					
					// pill
					Menu_blitPill(RGB_WHITE, screen, &(SDL_Rect){
						SCALE1(PADDING),
						SCALE1(oy + PADDING + (r * MENU_ROW_SIZE)),
						ow,
						SCALE1(MENU_ROW_SIZE)
					});
					text_color = COLOR_BLACK;
				}
				else {
					// shadow
					text = GFX_renderCached(font.medium, item, COLOR_BLACK);
					if (text) SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
						SCALE1(2 + PADDING + BUTTON_PADDING),
						SCALE1(1 + PADDING + oy + (r * MENU_ROW_SIZE)) + text_oy
					});
				}
				
				// text
				text = GFX_renderCached(font.medium, item, text_color);
				if (text) SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){
					SCALE1(PADDING + BUTTON_PADDING),
					SCALE1(oy + PADDING + (r * MENU_ROW_SIZE)) + text_oy
				});
				r += 1;
			}
			
			// slot preview
			if (selected==ITEM_SAVE || selected==ITEM_LOAD) {
				#define WINDOW_RADIUS 4 // TODO: this logic belongs in blitRect?
				#define PAGINATION_HEIGHT 6
				// unscaled
				int hw = DEVICE_WIDTH / 2;
				int hh = DEVICE_HEIGHT / 2;
				int pw = hw + SCALE1(WINDOW_RADIUS*2);
				int ph = hh + SCALE1(WINDOW_RADIUS*2 + PAGINATION_HEIGHT + WINDOW_RADIUS);
				ox = DEVICE_WIDTH - pw - SCALE1(PADDING);
				oy = (DEVICE_HEIGHT - ph) / 2;
				
				// window
				GFX_blitRect(ASSET_STATE_BG, screen, &(SDL_Rect){ox,oy,pw,ph});
				ox += SCALE1(WINDOW_RADIUS);
				oy += SCALE1(WINDOW_RADIUS);
				
				if (menu.preview_exists) { // has save, has preview
					if (strcmp(preview_path, menu.bmp_path)) { // read once per slot, not on every redraw
						SDL_FillRect(preview, NULL, 0);
						SDL_Surface* bmp = IMG_Load(menu.bmp_path);
						SDL_Surface* raw_preview = bmp ? SDL_ConvertSurface(bmp, screen->format, SDL_SWSURFACE) : NULL;
						if (raw_preview) {
							if (raw_preview->w==preview->w && raw_preview->h==preview->h) SDL_BlitSurface(raw_preview, NULL, preview, NULL); // the whole screen as it looked, already preview sized
							else if (raw_preview->w==DEVICE_WIDTH && raw_preview->h==DEVICE_HEIGHT) SDL_BlitScaled(raw_preview, NULL, preview, NULL);
							else Menu_scale(raw_preview, preview);
							SDL_FreeSurface(raw_preview);
						}
						if (bmp) SDL_FreeSurface(bmp);
						snprintf(preview_path, sizeof(preview_path), "%s", menu.bmp_path);
					}
					SDL_BlitSurface(preview, NULL, screen, &(SDL_Rect){ox,oy});
				}
				else {
					SDL_Rect preview_rect = {ox,oy,hw,hh};
					SDL_FillRect(screen, &preview_rect, 0);
					if (menu.save_exists) GFX_blitMessage(font.large, "No Preview", screen, &preview_rect);
					else GFX_blitMessage(font.large, "Empty Slot", screen, &preview_rect);
				}
				
				SDL_Surface* text = selected==ITEM_LOAD && RA_isHardcore() ? TTF_RenderUTF8_Blended(font.small, "Loading ends hardcore", COLOR_WHITE) : NULL;
				if (text) {
					// a heads up over the preview: loading turns this session's hardcore off
					SDL_Rect box = { ox + (hw - text->w)/2 - SCALE1(BUTTON_PADDING), oy + hh - text->h - SCALE1(BUTTON_PADDING*2), text->w + SCALE1(BUTTON_PADDING*2), text->h + SCALE1(BUTTON_PADDING) };
					GFX_blitRect(ASSET_DARK_GRAY_PILL, screen, &box);
					SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ box.x + SCALE1(BUTTON_PADDING), box.y + SCALE1(BUTTON_PADDING)/2 });
					SDL_FreeSurface(text);
				}
				
				// pagination
				ox += (pw-SCALE1(15*MENU_SLOT_COUNT))/2;
				oy += hh+SCALE1(WINDOW_RADIUS);
				for (int i=0; i<MENU_SLOT_COUNT; i++) {
					if (i==menu.slot)GFX_blitAsset(ASSET_PAGE, NULL, screen, &(SDL_Rect){ox+SCALE1(i*15),oy});
					else GFX_blitAsset(ASSET_DOT, NULL, screen, &(SDL_Rect){ox+SCALE1(i*15)+4,oy+SCALE1(2)});
				}
			}
			// play stats use the same spot when there's no slot preview (or disc picker) to show
			else if (!(menu.total_discs>1 && selected==ITEM_CONT)) {
				PlayTime current = play.saved;
				current.seconds = Play_getTotal();
				char total[32], session[32], sessions[16], average[32];
				formatPlayTime(current.seconds, total);
				formatPlayTime(Play_getSession(), session);
				sprintf(sessions, "%i", current.sessions);
				formatPlayTime(getAveragePlayTime(&current), average);
				char* labels[] = { "Play time", "This session", "Sessions", "Average" };
				char* values[] = { total, session, sessions, average };
				#define STATS_ROWS 4
				#define STATS_ROW_SIZE 22 // the stats box scales down with the menu so it clears the longest highlighted item

				// sized to fit its text so the box stays clear of the highlighted menu item
				int label_w = 0, value_w = 0;
				for (int i=0; i<STATS_ROWS; i++) {
					int w;
					TTF_SizeUTF8(font.small, labels[i], &w, NULL);
					label_w = MAX(label_w, w);
					TTF_SizeUTF8(font.small, values[i], &w, NULL);
					value_w = MAX(value_w, w);
				}
				int pw = label_w + value_w + SCALE1(BUTTON_PADDING*3);
				int ph = SCALE1(STATS_ROW_SIZE * STATS_ROWS + BUTTON_PADDING*2);
				ox = DEVICE_WIDTH - pw - SCALE1(PADDING);
				oy = (DEVICE_HEIGHT - ph) / 2;
				GFX_blitRect(ASSET_BLACK_PILL, screen, &(SDL_Rect){ox,oy,pw,ph}); // matches the title pill

				int stats_oy = (SCALE1(STATS_ROW_SIZE) - TTF_FontHeight(font.small)) / 2;
				for (int i=0; i<STATS_ROWS; i++) {
					int ty = oy + SCALE1(BUTTON_PADDING + i * STATS_ROW_SIZE) + stats_oy;
					text = GFX_renderCached(font.small, labels[i], COLOR_DARK_TEXT);
					if (text) SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + SCALE1(BUTTON_PADDING), ty});
					text = GFX_renderCached(font.small, values[i], COLOR_WHITE);
					if (text) SDL_BlitSurface(text, NULL, screen, &(SDL_Rect){ox + pw - SCALE1(BUTTON_PADDING) - text->w, ty});
				}
			}
	
			SDL_Surface* message_txt = menu_message_until && menu_message ? TTF_RenderUTF8_Blended(font.large, menu_message, COLOR_WHITE) : NULL;
			if (message_txt) {
				int pw = message_txt->w + SCALE1(BUTTON_PADDING*4);
				int ph = message_txt->h + SCALE1(BUTTON_PADDING*2);
				SDL_Rect box = { (screen->w-pw)/2, (screen->h-ph)/2, pw, ph };
				// its last moments fade: what was under it goes back over it, more each frame
				int left = (int32_t)(menu_message_until - SDL_GetTicks());
				SDL_Surface* under = left<MENU_MESSAGE_FADE_MS ? SDL_CreateRGBSurfaceWithFormat(0, pw, ph, screen->format->BitsPerPixel, screen->format->format) : NULL;
				if (under) SDL_BlitSurface(screen, &box, under, NULL);
				GFX_blitRect(ASSET_DARK_GRAY_PILL, screen, &box);
				SDL_BlitSurface(message_txt, NULL, screen, &(SDL_Rect){ box.x + (pw-message_txt->w)/2, box.y + (ph-message_txt->h)/2 });
				SDL_FreeSurface(message_txt);
				if (under) {
					SDL_SetSurfaceBlendMode(under, SDL_BLENDMODE_BLEND);
					SDL_SetSurfaceAlphaMod(under, 255 - 255 * MAX(left, 0) / MENU_MESSAGE_FADE_MS);
					SDL_BlitSurface(under, NULL, screen, &(SDL_Rect){ box.x, box.y });
					SDL_FreeSurface(under);
				}
			}
	
			GFX_flip(screen);
			dirty = 0;
			if (first_frame) {
				first_frame = 0;
				// slowed down only once the menu's showing: its first frame, and the saves starting behind it, at full speed
				PWR_setCPUSpeedAsync(CPU_SPEED_POWERSAVE); // (without waiting for it)
				LOG_info("menu: open in %u ms (capture %u, backdrop %u, setup %u, first frame %u)\n", SDL_GetTicks()-opened_at, captured_at-opened_at, dimmed_at-captured_at, setup_at-dimmed_at, SDL_GetTicks()-setup_at);
			}
		}
		else if (title_scrolls) { // just its strip: the rest of the menu, and any preview, stay as drawn
			SDL_Rect strip = { SCALE1(PADDING), SCALE1(PADDING), title_width, SCALE1(PILL_SIZE) };
			SDL_BlitSurface(backing, &strip, screen, &(SDL_Rect){ strip.x, strip.y });
			GFX_blitTitle(screen, rom_name, title_width);
			GFX_flip(screen);
		}
		else if (!menu_message_until && !show_setting && !GFX_settingFading() && !PAD_anyPressed()) PLAT_waitForInput(250); // still: asleep until a button (a quarter second at most, for the clock and battery)
		else GFX_sync();
		hdmimon();
	}
	Menu_waitForSaves(); // before the game runs again
	BGM_pause(); // fades out over the game's first moments, no waiting
	
	SDL_FreeSurface(preview);
	
	PAD_reset();

	uint32_t closing_at = SDL_GetTicks();
	GFX_clearAll();
	PWR_warn(1);
	
	if (!quit) {
		if (restore_w!=DEVICE_WIDTH || restore_h!=DEVICE_HEIGHT) {
			screen = GFX_resize(restore_w,restore_h,restore_p);
		}
		GFX_setEffect(screen_effect);
		GFX_clear(screen);
		video_refresh_callback(renderer.src, renderer.true_w, renderer.true_h, renderer.src_p);
		LOG_info("menu: game back on screen in %u ms\n", SDL_GetTicks()-closing_at);
		
		setOverclock(overclock); // restore overclock value
		if (rumble_strength) VIB_setStrength(rumble_strength);
		
		GFX_setVsync(prevent_tearing);
		if (!HAS_POWER_BUTTON) PWR_disableSleep();

		if (thread_video) {
			pthread_mutex_lock(&core_mx);
			should_run_core = 1;
			pthread_cond_signal(&core_go);
			pthread_mutex_unlock(&core_mx);
		}
	}
	else if (exists(NOUI_PATH)) PWR_powerOff(); // TODO: won't work with threaded core, only check this once per launch
	
	SDL_FreeSurface(menu.bitmap);
	menu.bitmap = NULL;
	if (menu.shot) SDL_FreeSurface(menu.shot);
	menu.shot = NULL;
	SDL_FreeSurface(backing);
	PWR_disableAutosleep();
	play.last_tick = SDL_GetTicks(); // don't count time spent in the menu
}

// TODO: move to PWR_*?
static unsigned getUsage(void) { // from picoarch
	long unsigned ticks = 0;
	long ticksps = 0;
	FILE *file = NULL;

	file = fopen("/proc/self/stat", "r");
	if (!file)
		goto finish;

	if (!fscanf(file, "%*d %*s %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu", &ticks))
		goto finish;

	ticksps = sysconf(_SC_CLK_TCK);

	if (ticksps)
		ticks = ticks * 100 / ticksps;

finish:
	if (file)
		fclose(file);

	return ticks;
}

static void trackFPS(void) {
	cpu_ticks += 1;
	static int last_use_ticks = 0;
	uint32_t now = SDL_GetTicks();
	if (now - sec_start>=1000) {
		double last_time = (double)(now - sec_start) / 1000;
		fps_double = fps_ticks / last_time;
		cpu_double = cpu_ticks / last_time;
		use_ticks = getUsage();
		if (use_ticks && last_use_ticks) {
			use_double = (use_ticks - last_use_ticks) / last_time;
		}
		last_use_ticks = use_ticks;
		sec_start = now;
		cpu_ticks = 0;
		fps_ticks = 0;
		
		// LOG_info("fps: %f cpu: %f\n", fps_double, cpu_double);
	}
}

static void limitFF(void) {
	static uint64_t ff_frame_time = 0;
	static uint64_t last_time = 0;
	static int last_max_speed = -1;
	if (last_max_speed!=max_ff_speed) {
		last_max_speed = max_ff_speed;
		ff_frame_time = 1000000 / (core.fps * (max_ff_speed + 1));
	}
	
	uint64_t now = getMicroseconds();
	if (fast_forward && max_ff_speed) {
		if (last_time == 0) last_time = now;
		int elapsed = now - last_time;
		if (elapsed>0 && elapsed<0x80000) {
			if (elapsed<ff_frame_time) {
				int delay = (ff_frame_time - elapsed) / 1000;
				if (delay>0 && delay<17) { // don't allow a delay any greater than a frame
					SDL_Delay(delay);
				}
			}
			last_time += ff_frame_time;
			return;
		}
	}
	last_time = now;
}

static void waitCoreIdle(void) { // threaded video, once should_run_core is 0: until the core thread finishes its frame
	for (int waited=0; waited<1000; waited++) { // (a second at most: a core stuck mid-frame shouldn't hang the menu too)
		pthread_mutex_lock(&core_mx);
		int idle = core_idle;
		pthread_mutex_unlock(&core_mx);
		if (idle) return;
		SDL_Delay(1);
	}
	LOG_warn("core thread didn't pause\n");
}
static void* coreThread(void *arg) {
	// (no drawing here: GL belongs to the main thread, which draws every frame. A flip from this thread took the
	// context with it, and the main thread's next flips failed: "The specified window has not been made current")
	while (!quit) {
		int run = 0;
		pthread_mutex_lock(&core_mx);
		run = should_run_core;
		core_idle = !run;
		pthread_mutex_unlock(&core_mx);
		
		if (run) {
			runFrame();
			limitFF();
			trackFPS();
		}
		else { // paused for the menu or a save: asleep until it's let go, instead of looking 1000 times a second
			pthread_mutex_lock(&core_mx);
			if (!should_run_core && !quit) {
				// (a backstop only: every resume, and quitting, signals it. Asleep in a game this is all that would run)
				struct timespec until;
				clock_gettime(CLOCK_REALTIME, &until);
				until.tv_sec += 1;
				pthread_cleanup_push((void (*)(void*))pthread_mutex_unlock, &core_mx); // (cancelled here, eg. by fast forward: not left locked)
				pthread_cond_timedwait(&core_go, &core_mx, &until);
				pthread_cleanup_pop(0);
			}
			pthread_mutex_unlock(&core_mx);
		}
	}
	pthread_exit(NULL);
}

// before the menu exists: the message, until A or B (or a few seconds)
static void cantOpen(void) {
	char* message = "This game couldn't be opened.\n\nThe file may be damaged, or not\na game this system runs.";
	char* pairs[] = {"A","OKAY", NULL};
	uint32_t until = SDL_GetTicks() + 6000;
	int dirty = 1;
	while (SDL_GetTicks()<until) {
		GFX_startFrame();
		PAD_poll();
		if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B)) break;
		if (dirty) {
			GFX_clear(screen);
			GFX_blitMessage(font.medium, message, screen, &(SDL_Rect){0,SCALE1(PADDING),screen->w,screen->h-SCALE1(PILL_SIZE+PADDING)});
			GFX_blitButtonGroup(pairs, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
}

int main(int argc , char* argv[]) {
	uint32_t quit_at = 0, ra_done = 0; // how long quitting takes, logged (up here since a failed start jumps past)
	LOG_info("MinArch\n");
	// a boot that resumes a game goes from launch.sh straight here: its steps join the boot's timings, until the
	// first frame (the menu touches minui_menu_up once it's been up, after which no game's start is a boot's)
	boot_stamps = !exists("/tmp/minui_menu_up");
	BOOT_stamp("minarch started");

	setOverclock(overclock); // default to normal
	// force a stack overflow to ensure asan is linked and actually working
	// char tmp[2];
	// tmp[2] = 'a';
	
	char core_path[MAX_PATH];
	char rom_path[MAX_PATH]; 
	char tag_name[MAX_PATH];
	
	strcpy(core_path, argv[1]);
	strcpy(rom_path, argv[2]);
	getEmuName(rom_path, tag_name);
	
	LOG_info("rom_path: %s\n", rom_path);

	screen = GFX_init(MODE_MENU);
	BOOT_stamp("  graphics up");
	PAD_init();
	DEVICE_WIDTH = screen->w;
	DEVICE_HEIGHT = screen->h;
	DEVICE_PITCH = screen->pitch;
	// LOG_info("DEVICE_SIZE: %ix%i (%i)\n", DEVICE_WIDTH,DEVICE_HEIGHT,DEVICE_PITCH);
	
	VIB_init();
	PWR_init();
	if (!HAS_POWER_BUTTON) PWR_disableSleep();
	MSG_init();
	
	// Overrides_init();
	
	HW_preload(); // a GPU core's GL library, for it to find (MINARCH_GLES=1 only)
	Core_open(core_path, tag_name);
	BOOT_stamp("  core opened");
	Game_open(rom_path); // nes tries to load gamegenie setting before this returns ffs
	BOOT_stamp("  game read (and unzipped)");
	if (!game.is_open) goto finish;
	Play_init();

	simple_mode = exists(SIMPLE_MODE_PATH);
	
	// restore options
	Config_load(); // before init?
	Config_init();
	Config_readOptions(); // cores with boot logo option (eg. gb) need to load options early
	Auto_load(); // where this game settled last time, when it learned it needs more
	setOverclock(overclock);
	GFX_setVsync(prevent_tearing);
	
	Core_init();
	
	// TODO: find a better place to do this
	// mixing static and loaded data is messy
	// why not move to Core_init()?
	// ah, because it's defined before options_menu...
	options_menu.items[1].desc = (char*)core.version;
	
	if (!Core_load()) { // a damaged file, or one this core can't run: say so, instead of a blank screen
		Config_free();
		cantOpen();
		goto finish;
	}
	BOOT_stamp("  core started and game loaded");
	RA_init((char*)core.tag, game.tmp_path[0] ? game.tmp_path : game.path, game.data, game.size, memory_map.num_descriptors ? &memory_map : NULL, getCoreMemory);
	Input_init(NULL);
	Config_readOptions(); // but others load and report options later (eg. nes)
	Config_readControls(); // restore controls (after the core has reported its defaults)
	Config_free();
		
	SND_init(core.sample_rate, core.fps);
	InitSettings(); // after we initialize audio
	Menu_init();
	if (HW_active()) SND_setBufferFrames(HW_SOUND_FRAMES);
	HW_start(); // before a state's loaded: parallel-n64 only has a machine to load it into after this
	BOOT_stamp("  sound and menu ready");
	State_resume();
	BOOT_stamp("  state resumed");
	Menu_initState(); // make ready for state shortcuts
	
	if (thread_video) {
		core_mx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
		core_rq = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
		core_go = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
		pthread_create(&core_pt, NULL, &coreThread, NULL);
	}
	
	PWR_warn(1);
	PWR_disableAutosleep();
	
	// force a vsync immediately before loop
	// for better frame pacing?
	GFX_clearAll();
	GFX_flip(screen);
	
	Special_init(); // after config
	
	sec_start = SDL_GetTicks();
	while (!quit) {
		GFX_startFrame();
		
		if (!thread_video) {
			uint64_t frame_from = getMicroseconds();
			HW_makeCurrent(); // (the menu or a message may have drawn since)
			HW_beforeFrame();
			runFrame();
			uint64_t frame_us = getMicroseconds() - frame_from;
			HW_afterFrame(frame_us);
			Auto_frame(frame_us);
			limitFF();
			trackFPS();
		}

		if (thread_video && !quit) {
			pthread_mutex_lock(&core_mx);
			// a frame, or a reason to stop waiting: a wake-up sent before this waits is otherwise lost, and once the
			// core thread has paused (menu, game switcher) or stopped no other one comes (it froze here before)
			while (!frame_ready && !quit && should_run_core && !switcher_requested) {
				struct timespec until;
				clock_gettime(CLOCK_REALTIME, &until);
				until.tv_nsec += 100 * 1000000;
				if (until.tv_nsec>=1000000000) {
					until.tv_sec += 1;
					until.tv_nsec -= 1000000000;
				}
				pthread_cond_timedwait(&core_rq, &core_mx, &until);
			}
			if (frame_ready && backbuffer) {
				video_refresh_callback_main(backbuffer->pixels,backbuffer->w,backbuffer->h,backbuffer->pitch);
				GFX_flip(screen);
			}
			frame_ready = 0;
			pthread_mutex_unlock(&core_mx);
		}

		Play_tick();
		RA_doFrame();
		RA_update();
		State_updateDeferredResume();
		if (thread_video && (show_menu || switcher_requested)) waitCoreIdle(); // nothing saves or draws under a running core
		if (show_menu) Menu_loop();
		if (switcher_requested) { // (the core thread asked, and is paused)
			switcher_requested = 0;
			Switcher_saveAndQuit();
		}
		
		if (toggle_thread && HW_active()) toggle_thread = 0; // a GPU core stays on this thread
		if (toggle_thread) {
			toggle_thread = 0;
			if (was_threaded && !thread_video) {
				// LOG_info("was fast forwarding while previously threaded (%i) so re-enabling threading %i\n", thread_video, !thread_video);
				// revert to pre-fast_forward state before toggling
				was_threaded = 0;
				thread_video = !thread_video;
			}
			// LOG_info("toggling thread from %i to %i\n", thread_video, !thread_video);
			thread_video = !thread_video;
			if (thread_video) {
				// enable
				core_mx = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
				core_rq = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
				core_go = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
				pthread_create(&core_pt, NULL, &coreThread, NULL);
			}
			else {
				// disable
				pthread_cancel(core_pt);
				pthread_join(core_pt,NULL);
				
				// force a vsync immediately before loop
				// for better frame pacing?
				GFX_clearAll();
				GFX_flip(screen);
			}
		}
		// LOG_info("frame duration: %ims\n", SDL_GetTicks()-frame_start);
		
		hdmimon();
		if (boot_stamps) {
			BOOT_stamp("game running (first frame)");
			boot_stamps = 0;
		}
	}

	if (thread_video) { // it stops at quit: done with the core before the core is unloaded
		pthread_mutex_lock(&core_mx);
		pthread_cond_signal(&core_go); // (paused for the menu it quit from: no waiting out its backstop)
		pthread_mutex_unlock(&core_mx);
		pthread_join(core_pt, NULL);
	}
	Play_save();
	quit_at = SDL_GetTicks();
	RA_quit();
	ra_done = SDL_GetTicks();
	Menu_quit();
	QuitSettings();
	
finish:

	BGM_stop(); // the music fades out while the game saves and the core shuts down
	Game_close();
	uint32_t core_at = SDL_GetTicks();
	Core_quit();
	uint32_t unload_at = SDL_GetTicks();
	Core_unload();
	if (quit_at) LOG_info("quit: achievements %ums, menu %ums, core and save %ums, audio %ums\n", ra_done-quit_at, core_at-ra_done, unload_at-core_at, SDL_GetTicks()-unload_at);
	Core_close();
	
	Config_quit();
	
	Special_quit();

	MSG_quit();
	PWR_quit();
	VIB_quit();
	SND_quit();
	PAD_quit();
	GFX_quit();
	
	buffer_dealloc();
	
	if (SND_leftOpen()) { // done with everything else: the end of the process lets go of the sound device
		fflush(stdout);
		fflush(stderr);
		_exit(EXIT_SUCCESS); // (exit()'s cleanup would run with SDL's audio thread still going)
	}
	return EXIT_SUCCESS;
}

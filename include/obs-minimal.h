#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* OBS 33.0.1 API Version: MAKE_SEMANTIC_VERSION(33, 0, 1) */
#define OBS_API_VERSION_33_0_1 0x21000001u

/* Log levels */
#define LOG_ERROR   100
#define LOG_WARNING 200
#define LOG_INFO    300
#define LOG_DEBUG   400

/* Source types */
enum obs_source_type {
	OBS_SOURCE_TYPE_INPUT = 0,
	OBS_SOURCE_TYPE_FILTER = 1,
	OBS_SOURCE_TYPE_TRANSITION = 2,
	OBS_SOURCE_TYPE_SCENE = 3,
};

/* Source capability flags (from libobs/obs-source.h) */
#define OBS_SOURCE_VIDEO       (1u << 0)
#define OBS_SOURCE_AUDIO       (1u << 1)
#define OBS_SOURCE_ASYNC       (1u << 2)
#define OBS_SOURCE_CUSTOM_DRAW (1u << 3)
#define OBS_SOURCE_INTERACTION (1u << 5)
#define OBS_SOURCE_COMPOSITE   (1u << 6)
#define OBS_SOURCE_SRGB        (1u << 15)

/* Graphics formats */
enum gs_color_format {
	GS_UNKNOWN = 0,
	GS_A8 = 1,
	GS_R8 = 2,
	GS_RGBA = 3,
	GS_BGRX = 4,
	GS_BGRA = 5,
	GS_R10G10B10A2 = 6,
	GS_RGBA16 = 7,
	GS_R16 = 8,
	GS_RGBA16F = 9,
	GS_RGBA32F = 10,
	GS_RG16F = 11,
	GS_RG32F = 12,
	GS_R16F = 13,
	GS_R32F = 14,
	GS_DXT1 = 15,
	GS_DXT3 = 16,
	GS_DXT5 = 17,
	GS_R8G8 = 18,
	GS_RGBA_UNORM = 19,
	GS_BGRX_UNORM = 20,
	GS_BGRA_UNORM = 21,
	GS_RG16 = 22,
};

enum gs_zstencil_format {
	GS_ZS_NONE = 0,
	GS_Z16 = 1,
	GS_Z24_S8 = 2,
	GS_Z32F = 3,
	GS_Z32F_S8X24 = 4,
};

enum gs_color_space {
	GS_CS_SRGB = 0,
	GS_CS_SRGB_16F = 1,
	GS_CS_709_EXTENDED = 2,
	GS_CS_709_SCRGB = 3,
};

enum obs_base_effect {
	OBS_EFFECT_DEFAULT = 0,
	OBS_EFFECT_DEFAULT_RECT = 1,
	OBS_EFFECT_OPAQUE = 2,
	OBS_EFFECT_SOLID = 3,
	OBS_EFFECT_BICUBIC = 4,
	OBS_EFFECT_LANCZOS = 5,
	OBS_EFFECT_BILINEAR_LOWRES = 6,
	OBS_EFFECT_PREMULTIPLIED_ALPHA = 7,
	OBS_EFFECT_REPEAT = 8,
	OBS_EFFECT_AREA = 9,
};

enum obs_allow_direct_render {
	OBS_NO_DIRECT_RENDERING = 0,
	OBS_ALLOW_DIRECT_RENDERING = 1,
};

#define GS_CLEAR_COLOR (1u << 0)

enum gs_blend_type {
	GS_BLEND_ZERO = 0,
	GS_BLEND_ONE = 1,
	GS_BLEND_SRCCOLOR = 2,
	GS_BLEND_INVSRCCOLOR = 3,
	GS_BLEND_SRCALPHA = 4,
	GS_BLEND_INVSRCALPHA = 5,
	GS_BLEND_DSTCOLOR = 6,
	GS_BLEND_INVDSTCOLOR = 7,
	GS_BLEND_DSTALPHA = 8,
	GS_BLEND_INVDSTALPHA = 9,
	GS_BLEND_SRCALPHASAT = 10,
};

struct vec4 {
	float x;
	float y;
	float z;
	float w;
};

enum obs_combo_type {
	OBS_COMBO_TYPE_INVALID = 0,
	OBS_COMBO_TYPE_EDITABLE = 1,
	OBS_COMBO_TYPE_LIST = 2,
	OBS_COMBO_TYPE_RADIO = 3,
};

enum obs_combo_format {
	OBS_COMBO_FORMAT_INVALID = 0,
	OBS_COMBO_FORMAT_INT = 1,
	OBS_COMBO_FORMAT_FLOAT = 2,
	OBS_COMBO_FORMAT_STRING = 3,
	OBS_COMBO_FORMAT_BOOL = 4,
};

enum obs_path_type {
	OBS_PATH_FILE = 0,
	OBS_PATH_FILE_SAVE = 1,
	OBS_PATH_DIRECTORY = 2,
};

enum obs_text_type {
	OBS_TEXT_DEFAULT = 0,
	OBS_TEXT_PASSWORD = 1,
	OBS_TEXT_MULTILINE = 2,
	OBS_TEXT_INFO = 3,
};

enum obs_group_type {
	OBS_COMBO_INVALID = 0,
	OBS_GROUP_NORMAL = 1,
	OBS_GROUP_CHECKABLE = 2,
};

/* Opaque OBS types */
typedef struct obs_module obs_module_t;
typedef struct obs_source obs_source_t;
typedef struct obs_data obs_data_t;
typedef struct obs_properties obs_properties_t;
typedef struct obs_property obs_property_t;
typedef struct gs_effect gs_effect_t;
typedef struct gs_effect_param gs_eparam_t;
typedef struct gs_texture_render gs_texrender_t;
typedef struct gs_texture gs_texture_t;
typedef struct text_lookup lookup_t;

struct obs_source_frame;
struct obs_audio_data;

typedef bool (*obs_property_modified_t)(obs_properties_t *props,
                                        obs_property_t *property,
                                        obs_data_t *settings);

/* Exact ABI layout verified against OBS Studio 33.0.1 (obs.pdb) */
struct obs_video_info {
	const char *graphics_module;
	uint32_t fps_num;
	uint32_t fps_den;
	uint32_t base_width;
	uint32_t base_height;
	uint32_t output_width;
	uint32_t output_height;
	int output_format;
	uint32_t adapter;
	bool gpu_conversion;
	int colorspace;
	int range;
	int scale_type;
};

struct obs_source_info {
	const char *id;
	enum obs_source_type type;
	uint32_t output_flags;

	const char *(*get_name)(void *type_data);
	void *(*create)(obs_data_t *settings, obs_source_t *source);
	void (*destroy)(void *data);

	uint32_t (*get_width)(void *data);
	uint32_t (*get_height)(void *data);

	void (*get_defaults)(obs_data_t *settings);
	obs_properties_t *(*get_properties)(void *data);
	void (*update)(void *data, obs_data_t *settings);

	void (*activate)(void *data);
	void (*deactivate)(void *data);
	void (*show)(void *data);
	void (*hide)(void *data);

	void (*video_tick)(void *data, float seconds);
	void (*video_render)(void *data, gs_effect_t *effect);

	struct obs_source_frame *(*filter_video)(void *data, struct obs_source_frame *frame);
	struct obs_audio_data *(*filter_audio)(void *data, struct obs_audio_data *audio);

	void (*enum_active_sources)(void *data, void *enum_callback, void *param);
	void (*save)(void *data, obs_data_t *settings);
	void (*load)(void *data, obs_data_t *settings);

	void *mouse_click;
	void *mouse_move;
	void *mouse_wheel;
	void *focus;
	void *key_click;

	void (*filter_remove)(void *data, obs_source_t *source);

	void *type_data;
	void (*free_type_data)(void *type_data);

	void *audio_render;
	void *enum_all_sources;

	void (*transition_start)(void *data);
	void (*transition_stop)(void *data);

	void (*get_defaults2)(void *type_data, obs_data_t *settings);
	obs_properties_t *(*get_properties2)(void *data, void *type_data);

	void *audio_mix;
	int icon_type;

	void *media_play_pause;
	void *media_restart;
	void *media_stop;
	void *media_next;
	void *media_previous;
	void *media_get_duration;
	void *media_get_time;
	void *media_set_time;
	void *media_get_state;

	uint32_t version;
	const char *unversioned_id;

	void *missing_files;
	enum gs_color_space (*video_get_color_space)(void *data, size_t count,
	                                             const enum gs_color_space *preferred_spaces);
	void (*filter_add)(void *data, obs_source_t *source);
	const char *(*get_dark_icon)(void *type_data);
	const char *(*get_light_icon)(void *type_data);
};

#ifdef __cplusplus
static_assert(sizeof(struct obs_source_info) == 424, "obs_source_info size mismatch with OBS 33.0.1");
static_assert(sizeof(struct obs_video_info) == 56, "obs_video_info size mismatch with OBS 33.0.1");
#endif

/* Imported functions from obs.dll */
void blog(int log_level, const char *format, ...);
uint32_t obs_get_version(void);
void obs_register_source_s(const struct obs_source_info *info, size_t size);

lookup_t *obs_module_load_locale(obs_module_t *module, const char *default_locale, const char *locale);
void text_lookup_destroy(lookup_t *lookup);
bool text_lookup_getstr(lookup_t *lookup, const char *lookup_val, const char **out);

obs_source_t *obs_filter_get_parent(const obs_source_t *filter);
obs_source_t *obs_filter_get_target(const obs_source_t *filter);

uint32_t obs_source_get_width(const obs_source_t *source);
uint32_t obs_source_get_height(const obs_source_t *source);
uint32_t obs_source_get_base_width(const obs_source_t *source);
uint32_t obs_source_get_base_height(const obs_source_t *source);
uint32_t obs_source_get_output_flags(const obs_source_t *source);
void obs_source_video_render(obs_source_t *source);
void obs_source_default_render(obs_source_t *source);
void obs_source_skip_video_filter(obs_source_t *filter);
bool obs_source_process_filter_begin(obs_source_t *filter, enum gs_color_format format,
                                     enum obs_allow_direct_render allow_direct);
void obs_source_process_filter_tech_end(obs_source_t *filter, gs_effect_t *effect,
                                        uint32_t width, uint32_t height, const char *tech_name);
obs_data_t *obs_source_get_settings(const obs_source_t *source);
void obs_source_update(obs_source_t *source, obs_data_t *settings);

gs_effect_t *obs_get_base_effect(enum obs_base_effect effect);
bool obs_get_video_info(struct obs_video_info *ovi);

void obs_enter_graphics(void);
void obs_leave_graphics(void);

void *gs_get_device_obj(void);
gs_texrender_t *gs_texrender_create(enum gs_color_format format, enum gs_zstencil_format zsformat);
void gs_texrender_destroy(gs_texrender_t *texrender);
void gs_texrender_reset(gs_texrender_t *texrender);
bool gs_texrender_begin(gs_texrender_t *texrender, uint32_t cx, uint32_t cy);
void gs_texrender_end(gs_texrender_t *texrender);
gs_texture_t *gs_texrender_get_texture(const gs_texrender_t *texrender);

gs_texture_t *gs_texture_create(uint32_t width, uint32_t height, enum gs_color_format color_format,
                                uint32_t levels, const uint8_t **data, uint32_t flags);
void gs_texture_destroy(gs_texture_t *tex);
void *gs_texture_get_obj(gs_texture_t *tex);

gs_eparam_t *gs_effect_get_param_by_name(const gs_effect_t *effect, const char *name);
void gs_effect_set_texture(gs_eparam_t *param, gs_texture_t *val);
void gs_effect_set_texture_srgb(gs_eparam_t *param, gs_texture_t *val);
void gs_effect_set_float(gs_eparam_t *param, float val);
bool gs_effect_loop(gs_effect_t *effect, const char *name);
void gs_draw_sprite(gs_texture_t *tex, uint32_t flip, uint32_t width, uint32_t height);

void gs_clear(uint32_t clear_flags, const struct vec4 *color, float depth, uint8_t stencil);
void gs_ortho(float left, float right, float top, float bottom, float znear, float zfar);
void gs_matrix_push(void);
void gs_matrix_pop(void);
void gs_matrix_identity(void);
void gs_viewport_push(void);
void gs_viewport_pop(void);
void gs_set_viewport(int x, int y, int width, int height);
void gs_blend_state_push(void);
void gs_blend_state_pop(void);
void gs_blend_function(enum gs_blend_type src, enum gs_blend_type dest);
void gs_enable_blending(bool enable);
bool gs_framebuffer_srgb_enabled(void);
void gs_enable_framebuffer_srgb(bool enable);

const char *obs_data_get_string(obs_data_t *data, const char *name);
bool obs_data_get_bool(obs_data_t *data, const char *name);
long long obs_data_get_int(obs_data_t *data, const char *name);
double obs_data_get_double(obs_data_t *data, const char *name);

void obs_data_set_default_string(obs_data_t *data, const char *name, const char *val);
void obs_data_set_default_bool(obs_data_t *data, const char *name, bool val);
void obs_data_set_default_int(obs_data_t *data, const char *name, long long val);
void obs_data_set_default_double(obs_data_t *data, const char *name, double val);
void obs_data_release(obs_data_t *data);

obs_properties_t *obs_properties_create(void);
obs_property_t *obs_properties_add_path(obs_properties_t *props, const char *name,
                                        const char *description, enum obs_path_type type,
                                        const char *filter, const char *default_path);
obs_property_t *obs_properties_add_group(obs_properties_t *props, const char *name,
                                         const char *description, enum obs_group_type type,
                                         obs_properties_t *group);
obs_property_t *obs_properties_add_bool(obs_properties_t *props, const char *name,
                                        const char *description);
obs_property_t *obs_properties_add_list(obs_properties_t *props, const char *name,
                                        const char *description, enum obs_combo_type type,
                                        enum obs_combo_format format);
obs_property_t *obs_properties_add_int_slider(obs_properties_t *props, const char *name,
                                              const char *description, int min, int max, int step);
obs_property_t *obs_properties_add_float_slider(obs_properties_t *props, const char *name,
                                                const char *description, double min, double max,
                                                double step);
obs_property_t *obs_properties_add_text(obs_properties_t *props, const char *name,
                                        const char *description, enum obs_text_type type);
obs_property_t *obs_properties_get(obs_properties_t *props, const char *property);

size_t obs_property_list_add_int(obs_property_t *p, const char *name, long long val);
size_t obs_property_list_add_string(obs_property_t *p, const char *name, const char *val);
void obs_property_set_visible(obs_property_t *p, bool visible);
void obs_property_set_modified_callback(obs_property_t *p, obs_property_modified_t modified);
void obs_property_set_long_description(obs_property_t *p, const char *long_description);

/* Module localization helpers implemented by plugin-main.cpp */
const char *obs_module_text(const char *lookup_string);

#ifdef __cplusplus
}
#endif

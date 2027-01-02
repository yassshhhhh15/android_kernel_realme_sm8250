/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SM8250_OPLUS_OFP_H
#define _LINUX_SM8250_OPLUS_OFP_H

#include <linux/notifier.h>
#include <linux/types.h>

struct device_node;
struct drm_connector;
struct drm_crtc;
struct drm_display_mode;

#define FP_ID_MAX_LENGTH		60
#define MAX_ID_AMOUNT			3
#define MAX_MESSAGE_SIZE		128

#define FP_DIRVER_NETLINK		1
#define FP_DRIVER_INTERRUPT		2

#define OPLUS_DISPLAY_POWER_OFF		0
#define OPLUS_DISPLAY_POWER_DOZE	1
#define OPLUS_DISPLAY_POWER_ON		2

enum fp_vendor {
	FP_FPC_1022 = 0,
	FP_FPC_1023 = 1,
	FP_FPC_1140 = 2,
	FP_FPC_1260 = 3,
	FP_FPC_1270 = 4,
	FP_GOODIX_5658 = 5,
	FP_FPC_1511 = 6,
	FP_GOODIX_3268 = 7,
	FP_GOODIX_5288 = 8,
	FP_GOODIX_5298 = 9,
	FP_GOODIX_5228 = 10,
	FP_GOODIX_OPTICAL_95 = 11,
	FP_GOODIX_5298_GLASS = 12,
	FP_SILEAD_OPTICAL_70 = 13,
	FP_FPC_1023_GLASS = 14,
	FP_EGIS_OPTICAL_ET713 = 15,
	FP_GOODIX_3626 = 16,
	FP_JIIOV_0302 = 23,
	FP_GOODIX_3688 = 25,
	FP_JIIOV_0301 = 32,
	FP_UNKNOWN = 35,
};

struct fp_underscreen_info {
	u8 touch_state;
	u8 area_rate;
	u16 x;
	u16 y;
};

struct netlink_msg_info {
	u8 netlink_cmd;
	struct fp_underscreen_info tp_info;
};

enum fingerprint_event {
	E_FP_EVENT_TEST = 0,
	E_FP_EVENT_IRQ = 1,
	E_FP_EVENT_SCR_OFF = 2,
	E_FP_EVENT_SCR_ON = 3,
	E_FP_EVENT_TP_TOUCHDOWN = 4,
	E_FP_EVENT_TP_TOUCHUP = 5,
	E_FP_EVENT_UI_READY = 6,
	E_FP_EVENT_UI_DISAPPEAR = 7,
	E_FP_EVENT_STOP_INTERRUPT = 8,
	E_FP_EVENT_MAX,
};

enum fingerprint_event_module {
	E_FP_TP = 0,
	E_FP_LCD = 1,
	E_FP_HAL = 2,
	E_FP_SENSOR = 3,
};

struct fingerprint_message_t {
	int module;
	int event;
	int in_size;
	char in_buf[MAX_MESSAGE_SIZE];
	int out_size;
	char out_buf[MAX_MESSAGE_SIZE];
};

enum sm8250_ofp_event {
	SM8250_OFP_UI_DISAPPEAR = 0,
	SM8250_OFP_UI_READY = 1,
	SM8250_OFP_SCR_OFF = 2,
	SM8250_OFP_SCR_ON = 3,
	/* The always-on display begins and ends, the panel stays on */
	SM8250_OFP_AOD_ON = 4,
	SM8250_OFP_AOD_OFF = 5,
};

struct oplus_display_bl_alpha {
	u32 brightness;
	u32 alpha;
};

struct oplus_display_panel_desc {
	const char *version;
	const char *manufacture;
	const char *panel_name;
	u32 max_brightness;
	u32 bpp;
	u32 dsc_enabled;
	u32 fps;
	const struct oplus_display_bl_alpha *fod_lut;
	size_t fod_lut_len;
	/*
	 * DC dimming: the panel stays at dc_level and the PCC makes it darker. The
	 * PCC has to be set before the level goes up from below dc_sync_level.
	 */
	u32 dc_level;
	u32 dc_sync_level;
	u32 dc_pcc_max;
	u32 dc_pcc_min;
	u32 osc_khz;	/* default of set_osc_clock() */
	bool sync_hbm_with_commit;
	bool hbm_exit_wait_vblank;
	bool hbm_exit_level_last;	/* set_hbm() ends with the level */
	struct device_node *(*get_of_node)(void *priv);
	struct drm_connector *(*get_connector)(void *priv);
	bool (*is_prepared)(void *priv);
	bool (*is_hbm_active)(void *priv);
	/*
	 * Optional, to turn set_hbm() on and off without a visible step. The
	 * panel then first goes to its highest normal level with begin_hbm(), and
	 * set_hbm() does the rest with a later frame. hbm_steps() is 2 if this is
	 * needed, 1 if set_hbm() is enough and 0 if the display is not on yet.
	 */
	unsigned int (*hbm_steps)(void *priv, bool enable);
	bool (*is_hbm_between)(void *priv);
	int (*begin_hbm)(void *priv, bool enable);
	/* When set_hbm() can change the level after begin_hbm() */
	ktime_t (*hbm_ready_time)(void *priv);
	/* Time between two refreshes, it can differ from the display mode */
	unsigned int (*refresh_us)(void *priv);
	int (*set_hbm)(void *priv, bool enable);
	u32 (*get_brightness)(void *priv);
	int (*set_brightness)(void *priv, u32 val);
	int (*set_refresh_rate)(void *priv, int vrefresh);
	int (*set_seed)(void *priv, u32 mode);
	int (*set_osc_clock)(void *priv, u32 khz);
	/* Optional. -ENODEV if the display is off, other errors can go away */
	int (*read_serial)(void *priv, u64 *serial);
	int (*get_dsc_slice)(void *priv, const struct drm_display_mode *mode,
			     u16 *slice_width, u16 *slice_height);
	int (*post_first_frame)(void *priv);
};

static inline bool fp_vendor_is_jiiov(enum fp_vendor vendor)
{
	return vendor == FP_JIIOV_0301 || vendor == FP_JIIOV_0302;
}

typedef int (*opticalfp_handler)(struct fp_underscreen_info *tp_info);

#if IS_ENABLED(CONFIG_SM8250_GOODIX_FP)
enum fp_vendor get_fpsensor_type(void);
void opticalfp_irq_handler_register(opticalfp_handler handler);
int opticalfp_irq_handler(struct fp_underscreen_info *tp_info);
int get_fp_driver_event_type(void);
void set_fp_driver_event_type(int type);
int send_fingerprint_message(int module, int event, void *data, unsigned int size);
int wait_fingerprint_event(void *data, unsigned int size,
			   struct fingerprint_message_t **msg);
int sm8250_ofp_register_client(struct notifier_block *nb);
int sm8250_ofp_unregister_client(struct notifier_block *nb);
void sm8250_ofp_notify(unsigned long event);
#else
static inline enum fp_vendor get_fpsensor_type(void) { return FP_UNKNOWN; }
static inline void opticalfp_irq_handler_register(opticalfp_handler handler) {}
static inline int opticalfp_irq_handler(struct fp_underscreen_info *tp_info) { return 0; }
static inline int get_fp_driver_event_type(void) { return FP_DIRVER_NETLINK; }
static inline void set_fp_driver_event_type(int type) {}
static inline int send_fingerprint_message(int module, int event, void *data,
					   unsigned int size) { return 0; }
static inline int wait_fingerprint_event(void *data, unsigned int size,
					 struct fingerprint_message_t **msg) { return -ENODEV; }
static inline int sm8250_ofp_register_client(struct notifier_block *nb) { return 0; }
static inline int sm8250_ofp_unregister_client(struct notifier_block *nb) { return 0; }
static inline void sm8250_ofp_notify(unsigned long event) {}
#endif

#if IS_ENABLED(CONFIG_DRM_OPLUS_DISPLAY_OFP)
int oplus_display_register_panel(const struct oplus_display_panel_desc *desc, void *priv);
void oplus_display_unregister_panel(void *priv);
void oplus_display_set_power_status(int status);
void sm8250_ofp_get_fod_dim(bool *fp_pressed, bool *dim_active, u32 *dim_alpha);
void sm8250_ofp_get_fod_state(bool *fp_pressed, bool *dim_active,
			      u32 *dim_alpha, bool *want_hbm, bool *sync_hbm);
/*
 * -EINPROGRESS requests a matching post_kickoff_hbm after encoder kickoff, which
 * returns it again if dim_tx_done has to follow.
 */
int sm8250_ofp_post_kickoff_hbm(struct drm_crtc *crtc);
int sm8250_ofp_dim_tx_done(struct drm_crtc *crtc, int status);
int sm8250_ofp_pre_kickoff_hbm(struct drm_crtc *crtc, bool want_hbm,
			       bool want_dim, bool dim_applied);
bool oplus_display_is_softiris_supported(void);
bool oplus_display_supports_seamless_fps(void);
int oplus_display_set_refresh_rate(int vrefresh);
int oplus_display_get_dsc_slice(const struct drm_display_mode *mode,
				u16 *slice_width, u16 *slice_height);
int oplus_display_post_first_frame(void);
void oplus_display_pcc_update(u32 red);
void oplus_display_wait_dc(u32 old, u32 level);
void oplus_display_wait_level(void);
bool oplus_display_dc_active(void);
bool oplus_display_in_aod(void);
void oplus_display_brightness_changed(u32 old, u32 level);
void oplus_display_set_boot_splash_height(u16 height);
u16 oplus_display_get_boot_splash_height(void);
#else
static inline int oplus_display_register_panel(const struct oplus_display_panel_desc *desc,
					       void *priv) { return 0; }
static inline void oplus_display_unregister_panel(void *priv) {}
static inline void oplus_display_pcc_update(u32 red) {}
static inline void oplus_display_wait_dc(u32 old, u32 level) {}
static inline bool oplus_display_dc_active(void) { return false; }
static inline bool oplus_display_in_aod(void) { return false; }
static inline void oplus_display_brightness_changed(u32 old, u32 level) {}
static inline void oplus_display_set_power_status(int status) {}
static inline void sm8250_ofp_get_fod_dim(bool *fp_pressed, bool *dim_active,
					  u32 *dim_alpha)
{
	if (fp_pressed)
		*fp_pressed = false;
	if (dim_active)
		*dim_active = false;
	if (dim_alpha)
		*dim_alpha = 0;
}
static inline void sm8250_ofp_get_fod_state(bool *fp_pressed, bool *dim_active,
					    u32 *dim_alpha, bool *want_hbm,
					    bool *sync_hbm)
{
	sm8250_ofp_get_fod_dim(fp_pressed, dim_active, dim_alpha);
	if (want_hbm)
		*want_hbm = false;
	if (sync_hbm)
		*sync_hbm = false;
}
static inline int sm8250_ofp_post_kickoff_hbm(struct drm_crtc *crtc) { return -EINPROGRESS; }
static inline void oplus_display_wait_level(void) {}
static inline int sm8250_ofp_dim_tx_done(struct drm_crtc *crtc, int status)
{ return 0; }
static inline int sm8250_ofp_pre_kickoff_hbm(struct drm_crtc *crtc, bool want_hbm,
					     bool want_dim, bool dim_applied)
{ return 0; }
static inline bool oplus_display_is_softiris_supported(void) { return false; }
static inline bool oplus_display_supports_seamless_fps(void) { return false; }
static inline int oplus_display_set_refresh_rate(int vrefresh) { return -EOPNOTSUPP; }
static inline int oplus_display_get_dsc_slice(const struct drm_display_mode *mode,
					      u16 *slice_width, u16 *slice_height)
{ return -EOPNOTSUPP; }
static inline int oplus_display_post_first_frame(void) { return 0; }
static inline void oplus_display_set_boot_splash_height(u16 height) {}
static inline u16 oplus_display_get_boot_splash_height(void) { return 0; }
#endif

#endif /* _LINUX_SM8250_OPLUS_OFP_H */

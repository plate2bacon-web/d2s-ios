/*
 * Galaxy Note 10+ (d2s): install files carried in the boot image into the
 * iOS root at boot, so user-space pieces (GPU test, later the GL library)
 * arrive with the kernel and nothing edits the HFS+ root from Linux.
 *
 * tools/mkfiles.py packs the files; tools/mkpayload.py --files places the
 * blob after the kernel (like the RAM disk) and records it in the ADT as
 * /chosen/memory-map "D2SFiles" = <phys, size>. Format (little endian):
 *
 *   "D2SFILE1" | u32 version 1 | u32 count
 *   count records, each 8-byte aligned:
 *     u32 size (whole record) | u16 op | u16 0 | u32 mode | u32 uid | u32 gid
 *     u32 path_len (with NUL) | u32 data_len | u32 0 | path | pad | data
 *   op 1: write always, op 2: write only if the path does not exist
 *
 * The root is read-only until launchd's own `mount -uw /`, so a kernel
 * thread waits for that (up to 120 s), then writes every file: open with
 * O_CREAT, truncate (vnode_open does not), write, set owner and mode.
 * d2s_files_wait() lets exec hold a process until this is done.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/namei.h>
#include <sys/conf.h>
#include <sys/ioccom.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/hakios.sta.h>
#include <miscfs/devfs/devfs.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <sys/hakios.net.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>

void d2s_files_start(void);
bool d2s_files_wait(uint32_t ms);

#if defined(D2S)
extern struct vnode *rootvnode;
extern void IOSleep(unsigned int milliseconds);
extern errno_t vnode_setsize(vnode_t, off_t, int ioflag, vfs_context_t);
extern uint32_t b2l_audio_sink(const int16_t *frames, uint32_t count);
extern void b2l_audio_volume_set(uint32_t below, uint32_t muted);
extern int d2s_kernel_rename(const char *from, const char *to);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void d2s_ssp_init(void);
extern int sync_internal(void);

/* ---- Exynos 9825 Samsung reboot mode sysctl (kern.d2s_reboot_mode) ----
 * 1 = normal iOS, 2 = OrangeFox Recovery (0x12345674), 3 = Download/Odin (0x12345671)
 */
static int
d2s_reboot_mode_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr || val <= 0) {
		return err;
	}
	uint32_t reason = 0x12345670u; /* SEC_RESET_REASON_UNKNOWN (normal) */
	if (val == 2) {
		reason = 0x12345674u;      /* SEC_RESET_REASON_RECOVERY (OrangeFox) */
	} else if (val == 3) {
		reason = 0x12345671u;      /* SEC_RESET_REASON_DOWNLOAD (Odin) */
	}
	printf("D2S REBOOT: mode=%d reason=0x%08x (syncing VFS...)\n", val, reason);
	sync_internal();
	IOSleep(300);
	volatile uint8_t *pmu = (volatile uint8_t *)ml_io_map(0x15860000ULL, 0x4000);
	if (!pmu) {
		return ENXIO;
	}
	/* INFORM2 (0x0808): bits[23:16] = 0x4E (SEC_REBOOT_NORMAL, prevents LPM screen) */
	uint32_t inf2 = *(volatile uint32_t *)(pmu + 0x0808u);
	inf2 = (inf2 & ~0x00ff0000u) | (0x4eu << 16);
	*(volatile uint32_t *)(pmu + 0x0808u) = inf2;
	/* INFORM3 (0x080C): SEC_DEBUG_PANIC_INFORM = reset reason */
	*(volatile uint32_t *)(pmu + 0x080cu) = reason;
	__asm__ volatile("dsb sy" ::: "memory");
	IOSleep(150);
	/* Exynos 9820/9825: RST_STAT = 0x0404, SWRESET = 0x3A00, trigger = (1 << 1) */
	*(volatile uint32_t *)(pmu + 0x0404u) = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(pmu + 0x3a00u) = (1u << 1);
	__asm__ volatile("dsb sy" ::: "memory");
	/* Fallback: PSCI_SYSTEM_RESET (0x84000009) */
	register uint64_t x0 __asm__("x0") = 0x84000009ULL;
	__asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3");
	for (;;) {
		__asm__ volatile("wfi");
	}
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, d2s_reboot_mode,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, d2s_reboot_mode_sysctl, "I",
    "Exynos 9825 reboot trigger (1=normal, 2=recovery/OrangeFox, 3=download)");

/* ---- Screen orientation sysctl (kern.d2s_orientation) ----
 * 1=Portrait, 2=PortraitUpsideDown, 3=LandscapeLeft, 4=LandscapeRight, 5=FaceUp, 6=FaceDown
 */
extern void sweet_hid_orientation(int orient);
static int d2s_current_orientation = 1;

void d2s_orientation_set(int val);
void
d2s_orientation_set(int val)
{
	if (val >= 1 && val <= 6 && val != d2s_current_orientation) {
		d2s_current_orientation = val;
		sweet_hid_orientation(val);
	}
}

static int
d2s_orientation_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int val = d2s_current_orientation;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) {
		return err;
	}
	if (val < 1 || val > 6) {
		return EINVAL;
	}
	d2s_current_orientation = val;
	sweet_hid_orientation(val);
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, d2s_orientation,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, d2s_orientation_sysctl, "I",
    "Display orientation override (1=Portrait, 2=UpsideDown, 3=LandscapeLeft, 4=LandscapeRight)");

/* ---- BCM4375 Bluetooth firmware loader (/d2s-wifi/bt.hcd) ---- */
#define D2S_BT_HCD_CAP     (256u << 10)
uint8_t *b2l_bt_hcd;
size_t b2l_bt_hcd_len;
volatile int b2l_bt_fw_state;

void b2l_bt_fw_release(void);
void
b2l_bt_fw_release(void)
{
	if (b2l_bt_hcd) {
		kfree_data(b2l_bt_hcd, D2S_BT_HCD_CAP);
		b2l_bt_hcd = NULL;
	}
	b2l_bt_hcd_len = 0;
}

/* ---- BCM4375 Wi-Fi firmware loader (/d2s-wifi/{fw.bin,nvram.txt,clm.blob}) ---- */
#define D2S_WIFI_FW_CAP    (2u << 20)
#define D2S_WIFI_NVRAM_CAP (64u << 10)
#define D2S_WIFI_CLM_CAP   (64u << 10)
#define D2S_WIFI_CONF_CAP  (4u << 10)
void *b2l_wifi_fw, *b2l_wifi_nvram, *b2l_wifi_clm, *b2l_wifi_conf;
size_t b2l_wifi_fw_len, b2l_wifi_nvram_len, b2l_wifi_clm_len, b2l_wifi_conf_len;
volatile int b2l_wifi_fw_state;
struct hakios_sta_join b2l_wifi_last_join;
volatile int b2l_wifi_last_join_valid;

struct d2s_saved_join {
	char magic[4]; /* "D2SJ" */
	struct hakios_sta_join join;
};

void d2s_wifi_save_join(const struct hakios_sta_join *j);
void
d2s_wifi_save_join(const struct hakios_sta_join *j)
{
	if (!j || j->ssid_length == 0 || j->ssid_length > 32 || j->passphrase_length > 64) {
		return;
	}
	vnode_t root = rootvnode;
	if (root == NULLVP || vfs_isrdonly(vnode_mount(root))) {
		return;
	}
	struct d2s_saved_join rec;
	bzero(&rec, sizeof(rec));
	memcpy(rec.magic, "D2SJ", 4);
	rec.join = *j;
	bzero(rec.join.bssid, sizeof(rec.join.bssid)); /* pick strongest BSSID for that SSID */

	if (b2l_wifi_last_join_valid && memcmp(&b2l_wifi_last_join, &rec.join, sizeof(rec.join)) == 0) {
		return;
	}
	b2l_wifi_last_join = rec.join;
	__asm__ volatile("dmb ish" ::: "memory");
	b2l_wifi_last_join_valid = 1;

	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = vnode_open("/d2s-wifi/last_join.bin", O_CREAT | FWRITE | O_NOFOLLOW, 0600,
	    VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (err == 0) {
		err = vnode_setsize(vp, 0, 0, ctx);
		if (err == 0) {
			int resid = 0;
			err = vn_rdwr(UIO_WRITE, vp, (caddr_t)&rec, (int)sizeof(rec), 0,
			    UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		}
		vnode_close(vp, FWRITE, ctx);
	}
	bzero(&rec, sizeof(rec));
	printf("D2S WIFI: saved auto-join profile (%u-byte ssid, err=%d)\n", j->ssid_length, err);
}

void b2l_wifi_fw_release(void);
void
b2l_wifi_fw_release(void)
{
	if (b2l_wifi_fw) {
		kfree_data(b2l_wifi_fw, D2S_WIFI_FW_CAP);
	}
	if (b2l_wifi_nvram) {
		kfree_data(b2l_wifi_nvram, D2S_WIFI_NVRAM_CAP);
	}
	if (b2l_wifi_clm) {
		kfree_data(b2l_wifi_clm, D2S_WIFI_CLM_CAP);
	}
	if (b2l_wifi_conf) {
		bzero(b2l_wifi_conf, D2S_WIFI_CONF_CAP);
		kfree_data(b2l_wifi_conf, D2S_WIFI_CONF_CAP);
	}
	b2l_wifi_fw = b2l_wifi_nvram = b2l_wifi_clm = b2l_wifi_conf = NULL;
}

static int
d2s_read_file_buf(const char *path, void *buf, size_t cap, size_t *out_len)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (err) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	err = vnode_getattr(vp, &va, ctx);
	if (!err && va.va_data_size > cap) {
		err = EFBIG;
	}
	size_t fsz = !err ? (size_t)va.va_data_size : 0;
	if (!err && fsz > 0) {
		int resid = 0;
		err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)fsz, 0, UIO_SYSSPACE, 0,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (!err) {
			*out_len = fsz - (size_t)resid;
		}
	}
	vnode_close(vp, FREAD, ctx);
	return err;
}

static void
d2s_wifi_fw_load(void)
{
	int on = 1;
	PE_parse_boot_argn("d2s_wifi", &on, sizeof(on));
	if (!on) {
		b2l_wifi_fw_state = -1;
		return;
	}
	b2l_wifi_fw = kalloc_data(D2S_WIFI_FW_CAP, Z_WAITOK | Z_ZERO);
	b2l_wifi_nvram = kalloc_data(D2S_WIFI_NVRAM_CAP, Z_WAITOK | Z_ZERO);
	if (!b2l_wifi_fw || !b2l_wifi_nvram) {
		b2l_wifi_fw_release();
		b2l_wifi_fw_state = -ENOMEM;
		return;
	}
	size_t fw_len = 0, nv_len = 0, clm_len = 0, cf_len = 0;
	int e = d2s_read_file_buf("/d2s-wifi/fw.bin", b2l_wifi_fw, D2S_WIFI_FW_CAP, &fw_len);
	if (!e) {
		e = d2s_read_file_buf("/d2s-wifi/nvram.txt", b2l_wifi_nvram, D2S_WIFI_NVRAM_CAP, &nv_len);
	}
	if (!e) {
		b2l_wifi_clm = kalloc_data(D2S_WIFI_CLM_CAP, Z_WAITOK | Z_ZERO);
		if (b2l_wifi_clm && d2s_read_file_buf("/d2s-wifi/clm.blob", b2l_wifi_clm, D2S_WIFI_CLM_CAP, &clm_len) == 0) {
			b2l_wifi_clm_len = clm_len;
		}
		b2l_wifi_conf = kalloc_data(D2S_WIFI_CONF_CAP, Z_WAITOK | Z_ZERO);
		if (b2l_wifi_conf && d2s_read_file_buf("/d2s-wifi/wifi.conf", b2l_wifi_conf, D2S_WIFI_CONF_CAP, &cf_len) == 0) {
			b2l_wifi_conf_len = cf_len;
		}
		struct d2s_saved_join rec;
		size_t jlen = 0;
		bzero(&rec, sizeof(rec));
		if (d2s_read_file_buf("/d2s-wifi/last_join.bin", &rec, sizeof(rec), &jlen) == 0 &&
		    jlen == sizeof(rec) && memcmp(rec.magic, "D2SJ", 4) == 0 &&
		    rec.join.ssid_length > 0 && rec.join.ssid_length <= 32 && rec.join.passphrase_length <= 64) {
			b2l_wifi_last_join = rec.join;
			__asm__ volatile("dmb ish" ::: "memory");
			b2l_wifi_last_join_valid = 1;
			printf("D2S WIFI: loaded auto-join profile (%u-byte ssid)\n", rec.join.ssid_length);
		}
		bzero(&rec, sizeof(rec));
		b2l_wifi_fw_len = fw_len;
		b2l_wifi_nvram_len = nv_len;
		__asm__ volatile("dmb ish" ::: "memory");
		b2l_wifi_fw_state = 1;
	} else {
		b2l_wifi_fw_release();
		b2l_wifi_fw_state = -e;
	}
	printf("D2S WIFI FW: load fw=%lu nvram=%lu clm=%lu conf=%lu err=%d\n",
	    (unsigned long)fw_len, (unsigned long)nv_len, (unsigned long)clm_len, (unsigned long)cf_len, e);
}

static void
d2s_bt_fw_load(void)
{
	int on = 1;
	PE_parse_boot_argn("d2s_bt", &on, sizeof(on));
	if (!on) {
		b2l_bt_fw_state = -1;
		return;
	}
	b2l_bt_hcd = (uint8_t *)kalloc_data(D2S_BT_HCD_CAP, Z_WAITOK | Z_ZERO);
	if (!b2l_bt_hcd) {
		b2l_bt_fw_state = -ENOMEM;
		return;
	}
	size_t len = 0;
	int e = d2s_read_file_buf("/d2s-wifi/bt.hcd", b2l_bt_hcd, D2S_BT_HCD_CAP, &len);
	if (!e && len > 0) {
		b2l_bt_hcd_len = len;
		__asm__ volatile("dmb ish" ::: "memory");
		b2l_bt_fw_state = 1;
	} else {
		b2l_bt_fw_release();
		b2l_bt_fw_state = e ? -e : -ENOENT;
	}
	printf("D2S BT FW: load /d2s-wifi/bt.hcd %lu bytes err=%d\n", (unsigned long)len, e);
}

/* ---- BCM4775B1 SSP firmware loader (/d2s-ssp/bcm_sensorhub_a1.bin) ---- */
#define D2S_SSP_FW_CAP     (512u << 10)
uint8_t *b2l_ssp_fw;
size_t b2l_ssp_fw_len;
volatile int b2l_ssp_fw_state;

void b2l_ssp_fw_release(void);
void
b2l_ssp_fw_release(void)
{
	if (b2l_ssp_fw) {
		kfree_data(b2l_ssp_fw, D2S_SSP_FW_CAP);
		b2l_ssp_fw = NULL;
	}
	b2l_ssp_fw_len = 0;
}

static void
d2s_ssp_fw_load(void)
{
	uint32_t shub = 0;
	if (!PE_parse_boot_argn("d2s_shub", &shub, sizeof(shub)) || shub == 0) {
		b2l_ssp_fw_state = -1;
		return;
	}
	b2l_ssp_fw = (uint8_t *)kalloc_data(D2S_SSP_FW_CAP, Z_WAITOK | Z_ZERO);
	if (!b2l_ssp_fw) {
		b2l_ssp_fw_state = -ENOMEM;
		return;
	}
	size_t len = 0;
	int e = d2s_read_file_buf("/d2s-ssp/bcm_sensorhub_a1.bin", b2l_ssp_fw, D2S_SSP_FW_CAP, &len);
	if (!e && len > 0) {
		b2l_ssp_fw_len = len;
		__asm__ volatile("dmb ish" ::: "memory");
		b2l_ssp_fw_state = 1;
	} else {
		b2l_ssp_fw_release();
		b2l_ssp_fw_state = e ? -e : -ENOENT;
	}
	printf("D2S SSP FW: load /d2s-ssp/bcm_sensorhub_a1.bin %lu bytes err=%d\n", (unsigned long)len, e);
}

/* ---- /dev/hakios-audio character device (s16 stereo 48 kHz -> D2SAudio.h) ---- */
struct d2s_haud_volume { uint32_t below, muted; };
#define D2S_HAUD_SET_VOLUME _IOW('r', 1, struct d2s_haud_volume)
#define D2S_HAUD_LOG        _IOW('r', 2, char[200])
static unsigned d2s_haud_log_lines;

static int
d2s_haud_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}
static int
d2s_haud_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}
static int
d2s_haud_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t buf[512];
	while (uio_resid(uio) > 0) {
		user_ssize_t n = uio_resid(uio);
		if (n > (user_ssize_t)sizeof(buf)) {
			n = sizeof(buf);
		}
		int e = uiomove((caddr_t)buf, (int)n, uio);
		if (e) {
			return e;
		}
		if (n >= 4) {
			(void)b2l_audio_sink(buf, (uint32_t)(n / 4));
		}
	}
	return 0;
}
static int
d2s_haud_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	if (cmd == D2S_HAUD_SET_VOLUME) {
		const struct d2s_haud_volume *v = (const struct d2s_haud_volume *)data;
		b2l_audio_volume_set(v->below, v->muted);
		printf("D2S AUDIO: ios-volume-set below=%u muted=%u\n", v->below, v->muted);
		return 0;
	}
	if (cmd == D2S_HAUD_LOG) {
		if (d2s_haud_log_lines++ < 500) {
			data[199] = 0;
			printf("D2S AUDIO HAL: %s", data);
		}
		return 0;
	}
	return ENOTTY;
}
static const struct cdevsw d2s_haud_cdevsw = {
	.d_open = d2s_haud_open, .d_close = d2s_haud_close, .d_read = eno_rdwrt,
	.d_write = d2s_haud_write, .d_ioctl = d2s_haud_ioctl, .d_stop = eno_stop,
	.d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc, .d_type = 0,
};

static void
d2s_audio_dev_init(void)
{
	int on = 1;
	PE_parse_boot_argn("d2s_audio_ios", &on, sizeof(on));
	if (!on) {
		return;
	}
	int major = cdevsw_add(-1, &d2s_haud_cdevsw);
	void *node = major < 0 ? NULL : devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-audio");
	printf("D2S AUDIO: /dev/hakios-audio major=%d node=%d\n", major, node != NULL);
}

static void
mkdir_one(const char *path, vfs_context_t ctx)
{
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t vp = NULLVP;

	NDINIT(&nd, CREATE, OP_MKDIR, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	nd.ni_flag |= NAMEI_NOFOLLOW_ANY;
	nd.ni_cnd.cn_flags |= WILLBEDIR;
	if (namei(&nd) != 0) {
		return;
	}
	if (nd.ni_vp == NULLVP && nd.ni_dvp != NULLVP && vnode_isdir(nd.ni_dvp)) {
		VATTR_INIT(&va);
		VATTR_SET(&va, va_type, VDIR);
		VATTR_SET(&va, va_mode, 0755);
		VATTR_SET(&va, va_uid, 0);
		VATTR_SET(&va, va_gid, 0);
		if (vn_mkdir(nd.ni_dvp, &vp, &nd, &va, ctx) == 0 && vp != NULLVP) {
			vnode_update_identity(vp, nd.ni_dvp, nd.ni_cnd.cn_nameptr,
			    nd.ni_cnd.cn_namelen, nd.ni_cnd.cn_hash,
			    VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT);
			vnode_put(vp);
		}
	}
	nameidone(&nd);
	if (nd.ni_vp != NULLVP) {
		vnode_put(nd.ni_vp);
	}
	if (nd.ni_dvp != NULLVP) {
		vnode_put(nd.ni_dvp);
	}
}

static void
mkdir_parents(const char *path, vfs_context_t ctx)
{
	char buf[256];
	size_t len = strlcpy(buf, path, sizeof(buf));
	if (len >= sizeof(buf)) {
		return;
	}
	for (size_t i = 1; i < len; i++) {
		if (buf[i] == '/') {
			buf[i] = '\0';
			mkdir_one(buf, ctx);
			buf[i] = '/';
		}
	}
}

#define OP_WRITE		1
#define OP_WRITE_IF_ABSENT	2

struct d2s_file_rec {
	uint32_t size;
	uint16_t op;
	uint16_t pad0;
	uint32_t mode, uid, gid;
	uint32_t path_len, data_len;
	uint32_t pad1;
};

static const uint8_t *blob;
static uint32_t blob_size;
static volatile int files_state;	/* 0 working, 1 done (or nothing to do) */

static int
write_one(const char *path, const void *data, uint32_t len, const struct d2s_file_rec *r)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err;

	if (r->op == OP_WRITE_IF_ABSENT && vnode_lookup(path, 0, &vp, ctx) == 0) {
		vnode_put(vp);
		return EEXIST;
	}
	mkdir_parents(path, ctx);
	err = vnode_open(path, O_CREAT | FWRITE | O_NOFOLLOW, (int)(r->mode & 07777),
	    VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (err) {
		return err;
	}
	err = vnode_setsize(vp, 0, 0, ctx);
	if (!err && len) {
		int resid = 0;
		err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, (int)len, 0,
		    UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (!err && resid) {
			err = EIO;
		}
	}
	if (!err) {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_SET(&va, va_uid, r->uid);
		VATTR_SET(&va, va_gid, r->gid);
		VATTR_SET(&va, va_mode, r->mode & 07777);
		err = vnode_setattr(vp, &va, ctx);
	}
	vnode_close(vp, FWRITE, ctx);
	return err;
}

static void
install(void)
{
	uint32_t count = *(const uint32_t *)(blob + 12), off = 16, ok = 0, kept = 0, bad = 0;
	for (uint32_t i = 0; i < count; i++) {
		const struct d2s_file_rec *r = (const struct d2s_file_rec *)(blob + off);
		if (off + sizeof(*r) > blob_size || r->size < sizeof(*r) || r->size > blob_size - off ||
		    r->path_len < 2 || sizeof(*r) + r->path_len > r->size) {
			printf("D2S FILES: record %u malformed, stopping\n", i);
			bad++;
			break;
		}
		const char *path = (const char *)(r + 1);
		uint32_t data_off = (uint32_t)sizeof(*r) + ((r->path_len + 7) & ~7u);
		if (path[r->path_len - 1] != 0 || path[0] != '/' || data_off + r->data_len > r->size) {
			printf("D2S FILES: record %u malformed, stopping\n", i);
			bad++;
			break;
		}
		int err = write_one(path, (const uint8_t *)r + data_off, r->data_len, r);
		if (err == EEXIST) {
			kept++;
		} else if (err) {
			bad++;
		} else {
			ok++;
		}
		printf("D2S FILES: %s (%u bytes, mode %o, %u:%u): %s, error %d\n", path, r->data_len,
		    r->mode & 07777, r->uid, r->gid,
		    err == EEXIST ? "kept" : err ? "FAILED" : "written", err == EEXIST ? 0 : err);
		off += r->size;
	}
	printf("D2S FILES: done, %u written, %u kept, %u failed\n", ok, kept, bad);
}

static void
d2s_audio_sync_virtual_audio(void)
{
	int want_va = 1;
	PE_parse_boot_argn("d2s_audio_va", &want_va, sizeof(want_va));
	if (want_va < 0) {
		return;
	}
	static const char *va_en = "/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin";
	static const char *va_dis = "/Library/Audio/Plug-Ins/HAL.disabled/VirtualAudio.plugin";
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	bool has_en = (vnode_lookup(va_en, 0, &vp, ctx) == 0);
	if (has_en) {
		vnode_put(vp);
		vp = NULLVP;
	}
	bool has_dis = (vnode_lookup(va_dis, 0, &vp, ctx) == 0);
	if (has_dis) {
		vnode_put(vp);
		vp = NULLVP;
	}
	if (want_va && !has_en && has_dis) {
		mkdir_parents(va_en, ctx);
		int err = d2s_kernel_rename(va_dis, va_en);
		printf("D2S AUDIO: VirtualAudio.plugin restored (%s -> %s) err=%d\n", va_dis, va_en, err);
	} else if (!want_va && has_en && !has_dis) {
		mkdir_parents(va_dis, ctx);
		int err = d2s_kernel_rename(va_en, va_dis);
		printf("D2S AUDIO: VirtualAudio.plugin disabled (%s -> %s) err=%d\n", va_en, va_dis, err);
	} else {
		printf("D2S AUDIO: VirtualAudio.plugin state en=%d dis=%d want=%d\n", has_en, has_dis, want_va);
	}
}

static void
d2s_profile_cache_refresh(void)
{
	static const char *mg_cur = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
	static const char *mg_bak = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.d2s-before-v100.plist";
	static const char *gfx_cur = "/private/var/mobile/Library/Preferences/com.apple.iokit.IOMobileGraphicsFamily.plist";
	static const char *gfx_bak = "/private/var/mobile/Library/Preferences/com.apple.iokit.IOMobileGraphicsFamily.d2s-before-v100.plist";
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(mg_bak, 0, &vp, ctx) == 0) {
		vnode_put(vp);
		return;
	}
	if (vnode_lookup(gfx_cur, 0, &vp, ctx) == 0) {
		vnode_put(vp);
		int gerr = d2s_kernel_rename(gfx_cur, gfx_bak);
		printf("D2S PROFILE: reset Display Zoom (%s) err=%d\n", gfx_cur, gerr);
	}
	if (vnode_lookup(mg_cur, 0, &vp, ctx) == 0) {
		vnode_put(vp);
		int err = d2s_kernel_rename(mg_cur, mg_bak);
		printf("D2S PROFILE: backed up stale MobileGestalt cache (%s) err=%d\n", mg_bak, err);
	}
}

static void
files_thread(__unused void *arg, __unused wait_result_t wr)
{
	int waited = 0;
	while (waited < 120000) {
		vnode_t root = rootvnode;
		if (root != NULLVP && !vfs_isrdonly(vnode_mount(root))) {
			break;
		}
		IOSleep(50);
		waited += 50;
	}
	if (waited >= 120000) {
		printf("D2S FILES: root still read-only after 120 s, nothing installed\n");
	} else {
		printf("D2S FILES: root writable after %d ms\n", waited);
		d2s_profile_cache_refresh();
		d2s_audio_sync_virtual_audio();
		if (blob != NULL && blob_size >= 16) {
			install();
		}
		d2s_wifi_fw_load();
		d2s_bt_fw_load();
		d2s_ssp_fw_load();
	}
	files_state = 1;
}

void
d2s_files_start(void)
{
	DTEntry mm;
	void const *prop;
	unsigned int size;
	d2s_audio_dev_init();
	hakios_net_init();
	d2s_ssp_init();
	files_state = 1;
	blob = NULL;
	blob_size = 0;
	if (SecureDTLookupEntry(NULL, "/chosen/memory-map", &mm) == kSuccess &&
	    SecureDTGetProperty(mm, "D2SFiles", &prop, &size) == kSuccess && size >= 16) {
		const uint64_t *range = prop;
		const uint8_t *b = (const uint8_t *)ml_static_ptovirt((vm_offset_t)range[0]);
		uint32_t bs = (uint32_t)range[1];
		if (b != NULL && bs >= 16 && memcmp(b, "D2SFILE1", 8) == 0 &&
		    *(const uint32_t *)(b + 8) == 1) {
			blob = b;
			blob_size = bs;
			printf("D2S FILES: %u files in the boot image (%u bytes)\n",
			    *(const uint32_t *)(blob + 12), blob_size);
		} else {
			printf("D2S FILES: blob at %#llx (%u bytes) is not D2SFILE1 v1\n", range[0], bs);
		}
	}
	files_state = 0;
	thread_t th;
	if (kernel_thread_start(files_thread, NULL, &th) != KERN_SUCCESS) {
		printf("D2S FILES: no thread\n");
		files_state = 1;
		return;
	}
	thread_deallocate(th);
}

/* Wait up to ms for the install; true if it finished. */
bool
d2s_files_wait(uint32_t ms)
{
	for (uint32_t t = 0; files_state == 0 && t < ms; t += 10) {
		IOSleep(10);
	}
	return files_state != 0;
}
#else
void
d2s_files_start(void)
{
}

bool
d2s_files_wait(__unused uint32_t ms)
{
	return true;
}
#endif /* D2S */

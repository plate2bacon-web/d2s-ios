/*
 * Built-in AMFI interface for SWEET and A5XELTE.
 *
 * On Apple platforms AppleMobileFileIntegrity registers this interface and
 * provides entitlements through the closed CoreEntitlements library. SWEET
 * has neither, and code signing reaches it on every exec (ubc_cs_blob_add).
 *
 * Entitlements: when a code signature is added, its XML entitlements blob
 * (already checked against the code directory) is parsed into a
 * SweetEntitlements object (iokit/Kernel/arm/SweetEntitlements.cpp), set as
 * the blob's csb_entitlements, and every query is answered from it. DER-only
 * signatures get none. Code signature and page hash validation stay with the
 * kernel. Trust caches remain unavailable (no Image4), so the TrustCache
 * interface is left at version 0.
 *
 * Platform binaries: AMFI marks binaries whose cdhash is in a trust cache
 * as platform binaries from its vnode_check_signature MAC hook. Without
 * trust caches, the SWEET policy below marks every binary on the root
 * filesystem instead (the iOS system binaries are ad-hoc signed and are
 * platform binaries only through the static trust cache).
 *
 * Interfaces no kernel path uses on SWEET (they serve other Apple kexts)
 * panic with a clear message instead of being NULL.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A5XELTE)
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
#define PORT_NAME "A5XELTE"
#else
#define PORT_NAME "SWEET"
#endif

#include <kern/debug.h>
#include <kern/startup.h>
#include <libkern/amfi/amfi.h>
#include <mach/kern_return.h>
#include <sys/codesign.h>
#include <sys/mount.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/ubc_internal.h>
#include <sys/vnode.h>
#include <security/mac_policy.h>

/* iokit/Kernel/arm/SweetEntitlements.cpp */
void *sweet_entitlements_create(const CS_GenericBlob *blob, size_t blob_len);
void *sweet_entitlements_copy_dict(const void *ent);
bool sweet_entitlements_copy_xml(const void *ent, CS_GenericBlob **out);
bool sweet_entitlements_bool(const void *ent, const char *name);
bool sweet_entitlements_string(const void *ent, const char *name, const char *value);
void *sweet_entitlements_copy_object(const void *ent, const char *name);
unsigned int sweet_entitlements_count(const void *ent);
extern void osobject_release(void *object);

/* boot-arg sweet_amfi_debug=1: log the entitlements attached to each signature. */
static TUNABLE(uint32_t, sweet_amfi_debug, "sweet_amfi_debug", 0);

/* The entitlements object of a process's main binary, or NULL. */
static void *
sweet_proc_entitlements(proc_t proc)
{
	struct cs_blob *blob = csproc_get_blob(proc);
	return blob != NULL ? csblob_os_entitlements_get(blob) : NULL;
}

static void
sweet_amfi_entitlements_invalidate(__unused void *os_entitlements)
{
	/* Queries already require a valid signature (csblob_get_entitlements). */
}

static void *
sweet_amfi_entitlements_as_dict(void *os_entitlements)
{
	return sweet_entitlements_copy_dict(os_entitlements);
}

static CEError_t
sweet_amfi_entitlements_query(__unused void *os_entitlements,
    __unused uint8_t cdhash[CS_CDHASH_LEN], __unused CEQuery_t query,
    __unused size_t query_length)
{
	panic(PORT_NAME " AMFI: CoreEntitlements queries are not implemented");
}

static bool
sweet_amfi_entitlements_get_transmuted(__unused void *os_entitlements,
    __unused const CS_GenericBlob **blob)
{
	return false;
}

static bool
sweet_amfi_entitlements_get_xml(void *os_entitlements, CS_GenericBlob **blob)
{
	return sweet_entitlements_copy_xml(os_entitlements, blob);
}

static bool
sweet_amfi_get_legacy_profile_exemptions(__unused const uint8_t **profile,
    __unused size_t *profile_length)
{
	return false;
}

static bool
sweet_amfi_get_udid(__unused const uint8_t **udid, __unused size_t *udid_length)
{
	return false;
}

static void *
sweet_amfi_query_context_to_object(__unused CEQueryContext_t ctx)
{
	panic(PORT_NAME " AMFI: CoreEntitlements query contexts are not implemented");
}

static kern_return_t
sweet_amfi_adjust_with_monitor(__unused void *os_entitlements,
    __unused const CEQueryContext_t ce_ctx, __unused const void *monitor_sig_obj,
    __unused const char *identity, __unused const uint32_t code_signing_flags)
{
	/* SWEET has no code signing monitor. */
	return KERN_NOT_SUPPORTED;
}

/*
 * Attach the parsed XML entitlements to a code signature being added. This
 * must happen in the vnode_check_signature MAC hook, like AMFI does: later,
 * converting a 4K-page signature to multilevel hashes drops the XML blob.
 * Nothing is granted when the blob is missing, unreadable or does not match
 * its code directory hash.
 */
static void
sweet_amfi_attach_entitlements(struct cs_blob *code_signing_blob)
{
	void *xml = NULL;
	size_t xml_len = 0;
	const char *identity = csblob_get_identity(code_signing_blob);
	bool trace_container = identity != NULL &&
	    (strcmp(identity, "com.apple.backboardd") == 0 ||
	    strcmp(identity, "com.apple.containermanagerd") == 0);

	if (csblob_get_entitlements(code_signing_blob, &xml, &xml_len) != 0) {
		printf(PORT_NAME " AMFI: %s: entitlements do not match the code directory, granting none\n",
		    csblob_get_identity(code_signing_blob));
		return;
	}
	if (xml == NULL) {
		if (trace_container) {
			printf(PORT_NAME " container: %s has no XML entitlements\n", identity);
		}
		return;                 /* no XML entitlements */
	}
	void *ent = sweet_entitlements_create(xml, xml_len);
	if (ent == NULL) {
		printf(PORT_NAME " AMFI: %s: unreadable entitlements (%zu bytes), granting none\n",
		    csblob_get_identity(code_signing_blob), xml_len);
		return;
	}
	if (trace_container) {
		printf(PORT_NAME " container: %s XML entitlements=%u system-container=%d\n",
		    identity, sweet_entitlements_count(ent),
		    sweet_entitlements_bool(ent, "com.apple.security.system-container"));
	}
	if (sweet_amfi_debug) {
		/* The test keys only exist in tools/mkinit.py test signatures. */
		printf(PORT_NAME " AMFI: %s: %u entitlements (test: bool %d string %d array %d)\n",
		    csblob_get_identity(code_signing_blob), sweet_entitlements_count(ent),
		    sweet_entitlements_bool(ent, "com.apple.private.sweet.test-bool"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-string", "hello"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-array", "two"));
	}
	csblob_os_entitlements_set(code_signing_blob, ent);    /* takes a reference */
	osobject_release(ent);
}

static kern_return_t
sweet_amfi_adjust_without_monitor(__unused void *os_entitlements,
    __unused struct cs_blob *code_signing_blob)
{
	/* Entitlements were attached in sweet_amfi_vnode_check_signature. */
	return KERN_SUCCESS;
}

static kern_return_t
sweet_amfi_query_boolean(const void *os_entitlements, const char *entitlement_name)
{
	return sweet_entitlements_bool(os_entitlements, entitlement_name) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_boolean_with_proc(const proc_t proc, const char *entitlement_name)
{
	return sweet_amfi_query_boolean(sweet_proc_entitlements(proc), entitlement_name);
}

static kern_return_t
sweet_amfi_query_string(const void *os_entitlements,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_entitlements_string(os_entitlements, entitlement_name, entitlement_value) ?
	       KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_string_with_proc(const proc_t proc,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_amfi_query_string(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_value);
}

static kern_return_t
sweet_amfi_copy_object(const void *os_entitlements,
    const char *entitlement_name, void **entitlement_object)
{
	void *obj = sweet_entitlements_copy_object(os_entitlements, entitlement_name);
	if (entitlement_object) {
		*entitlement_object = obj;
	} else if (obj) {
		osobject_release(obj);
	}
	return obj ? KERN_SUCCESS : KERN_NOT_FOUND;
}

static kern_return_t
sweet_amfi_copy_object_with_proc(const proc_t proc,
    const char *entitlement_name, void **entitlement_object)
{
	return sweet_amfi_copy_object(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_object);
}

static const amfi_t sweet_amfi = {
	.OSEntitlements_invalidate = sweet_amfi_entitlements_invalidate,
	.OSEntitlements_asdict = sweet_amfi_entitlements_as_dict,
	.OSEntitlements_query = sweet_amfi_entitlements_query,
	.OSEntitlements_get_transmuted = sweet_amfi_entitlements_get_transmuted,
	.OSEntitlements_get_xml = sweet_amfi_entitlements_get_xml,
	/* CoreEntitlements is only used by the PMAP_CS code signing monitor. */
	.get_legacy_profile_exemptions = sweet_amfi_get_legacy_profile_exemptions,
	.get_udid = sweet_amfi_get_udid,
	.query_context_to_object = sweet_amfi_query_context_to_object,
	/* .TrustCache stays version 0: trust caches are unavailable without Image4. */
	.OSEntitlements = {
		.version = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContextWithMonitor = sweet_amfi_adjust_with_monitor,
		.adjustContextWithoutMonitor = sweet_amfi_adjust_without_monitor,
		.queryEntitlementBoolean = sweet_amfi_query_boolean,
		.queryEntitlementBooleanWithProc = sweet_amfi_query_boolean_with_proc,
		.queryEntitlementString = sweet_amfi_query_string,
		.queryEntitlementStringWithProc = sweet_amfi_query_string_with_proc,
		.copyEntitlementAsOSObject = sweet_amfi_copy_object,
		.copyEntitlementAsOSObjectWithProc = sweet_amfi_copy_object_with_proc,
	},
};

__startup_func
static void
sweet_amfi_register(void)
{
	amfi_interface_register(&sweet_amfi);
	printf(PORT_NAME " AMFI: built-in interface registered (XML entitlements)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, sweet_amfi_register);

/*
 * The signature reached this hook validated, so mark it CS_SIGNED like AMFI
 * does: exec copies the flag to the process, and csproc_get_blob() (csops
 * status, cdhash, platform and entitlement queries by process) ignores
 * processes without it. Every signed binary on the root filesystem is a
 * platform binary. New signatures (ubc_cs_blob_add passes its writable copy;
 * revalidation passes the read-only blob itself) get their entitlements here.
 */
static int
sweet_amfi_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, __unused unsigned int *signer_type,
    __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	mount_t mp = vnode_mount(vp);
	*cs_flags |= CS_SIGNED;
	if (mp != NULL && (vfs_flags(mp) & MNT_ROOTFS)) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	if (cs_blob != cs_blob->csb_ro_addr && cs_blob->csb_entitlements == NULL) {
		sweet_amfi_attach_entitlements(cs_blob);
	}
	return 0;
}

/*
 * Policy "Sandbox": libsystem_sandbox calls __mac_syscall("Sandbox", op,
 * arg). Without a policy of that name every call fails with ENOPOLICY and
 * launchd reports mach lookups as "error = 159: Sandbox restriction"
 * (backboardd cannot reach mobilegestalt or iohideventsystem; tccd:
 * "profile not found"). SWEET runs without a sandbox: operations succeed
 * (checks allow, profile init is accepted); the few that must return
 * data (container paths, extension tokens) fail with ENOENT. The first
 * use of each operation number is logged.
 */
static uint64_t sweet_sandbox_seen[4];

#define SWEET_SBX_OP_EXT_ISSUE          5
#define SWEET_SBX_OP_EXT_CONSUME        6
#define SWEET_SBX_OP_CONTAINER_EXPECTED 0x43
#define SWEET_SBX_EXT_LOG_MAX           8

static uint64_t sweet_sandbox_ext_serial;
static int sweet_sandbox_ext_logged;

static int
sweet_sandbox_extension_issue(struct proc *p, user_addr_t arg)
{
	uint64_t a[7];
	int error = copyin(arg, a, sizeof(a));
	if (error != 0) {
		return error;
	}
	if (a[4] == 0) {
		return EINVAL;
	}
	char name[96] = "";
	size_t done = 0;
	if (a[0] != 0) {
		(void)copyinstr((user_addr_t)a[0], name, sizeof(name), &done);
		name[sizeof(name) - 1] = '\0';
	}
	uint64_t serial = __atomic_fetch_add(&sweet_sandbox_ext_serial, 1, __ATOMIC_RELAXED) + 1;
	char token[160];
	snprintf(token, sizeof(token), "D2S-%llu;%llu;%s",
	    (unsigned long long)serial, (unsigned long long)a[1], name);
	if (__atomic_load_n(&sweet_sandbox_ext_logged, __ATOMIC_RELAXED) < SWEET_SBX_EXT_LOG_MAX &&
	    __atomic_fetch_add(&sweet_sandbox_ext_logged, 1, __ATOMIC_RELAXED) < SWEET_SBX_EXT_LOG_MAX) {
		char pname[32];
		proc_name(proc_pid(p), pname, sizeof(pname));
		printf(PORT_NAME " Sandbox: %s issued extension type %llu '%s'\n", pname,
		    (unsigned long long)a[1], name);
	}
	return copyout(token, (user_addr_t)a[4], strlen(token) + 1);
}

static int
sweet_sandbox_extension_consume(user_addr_t arg)
{
	uint64_t a[3];
	int error = copyin(arg, a, sizeof(a));
	if (error != 0) {
		return error;
	}
	if (a[0] == 0 || a[2] == 0) {
		return EINVAL;
	}
	uint64_t handle = __atomic_fetch_add(&sweet_sandbox_ext_serial, 1, __ATOMIC_RELAXED) + 1;
	return copyout(&handle, (user_addr_t)a[2], sizeof(handle));
}

static int
sweet_sandbox_container_expected(user_addr_t arg)
{
	user_addr_t out[2];
	uint64_t zero = 0;
	int error = copyin(arg, out, sizeof(out));
	for (int i = 0; error == 0 && i < 2; i++) {
		if (out[i] != 0) {
			error = copyout(&zero, out[i], sizeof(zero));
		}
	}
	return error;
}

static int
sweet_sandbox_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 256 && !(sweet_sandbox_seen[call / 64] & (1ULL << (call % 64)))) {
		sweet_sandbox_seen[call / 64] |= 1ULL << (call % 64);
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf(PORT_NAME " Sandbox: %s op %d (0x%x)\n", name, call, call);
	}
	switch (call) {
	case SWEET_SBX_OP_EXT_ISSUE:
		return sweet_sandbox_extension_issue(p, arg);
	case SWEET_SBX_OP_EXT_CONSUME:
		return sweet_sandbox_extension_consume(arg);
	case SWEET_SBX_OP_CONTAINER_EXPECTED:
		return sweet_sandbox_container_expected(arg);
	case 4:         /* container path (audit token / pid) */
		return ENOENT;
	default:
		return 0;
	}
}

static const struct mac_policy_ops sweet_amfi_mac_ops = {
	.mpo_vnode_check_signature = sweet_amfi_vnode_check_signature,
};

/*
 * Privileges for non-root processes come from MAC policies (priv_check_cred
 * -> mac_priv_grant); on iOS Sandbox/AMFI grant them. Without a grant UIKit
 * apps die in CoreAnimation setup: work_interval_create(CA_CLIENT) needs
 * PRIV_WORK_INTERVAL ("Failed to create work interval", SpringBoard).
 * Grant that one; log the first denial of each other privilege per process.
 */
#define SWEET_PRIV_LOG_MAX      64
static struct {
	int  priv;
	char name[20];
} sweet_priv_logged[SWEET_PRIV_LOG_MAX];
static int sweet_priv_logged_count;

static int
sweet_sandbox_priv_grant(kauth_cred_t cred __unused, int priv)
{
	if (priv == PRIV_WORK_INTERVAL ||
	    (priv >= 1000 && priv <= 1024) ||
	    (priv >= 10000 && priv <= 10030) ||
	    (priv >= 12000 && priv <= 12016) ||
	    (priv >= 14000 && priv <= 14016)) {
		return 0;
	}
	char name[20];
	proc_selfname(name, sizeof(name));
	if (strcmp(name, "bluetoothd") == 0 ||
	    strcmp(name, "wifid") == 0 ||
	    strcmp(name, "configd") == 0 ||
	    strcmp(name, "mediaserverd") == 0 ||
	    strcmp(name, "backboardd") == 0 ||
	    strcmp(name, "SpringBoard") == 0) {
		return 0;
	}
	for (int i = 0; i < sweet_priv_logged_count; i++) {
		if (sweet_priv_logged[i].priv == priv &&
		    strncmp(sweet_priv_logged[i].name, name, sizeof(name)) == 0) {
			return EPERM;
		}
	}
	if (sweet_priv_logged_count < SWEET_PRIV_LOG_MAX) {
		sweet_priv_logged[sweet_priv_logged_count].priv = priv;
		strlcpy(sweet_priv_logged[sweet_priv_logged_count].name, name, sizeof(name));
		sweet_priv_logged_count++;
		printf(PORT_NAME " Sandbox: %s privilege %d denied\n", name, priv);
	}
	return EPERM;
}

static const struct mac_policy_ops sweet_sandbox_mac_ops = {
	.mpo_policy_syscall = sweet_sandbox_syscall,
	.mpo_priv_grant = sweet_sandbox_priv_grant,
};

static struct mac_policy_conf sweet_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = PORT_NAME " permissive sandbox stand-in",
	.mpc_ops = &sweet_sandbox_mac_ops,
};

static mac_policy_handle_t sweet_sandbox_mac_handle;

static struct mac_policy_conf sweet_amfi_mac_conf = {
	.mpc_name = PORT_NAME " AMFI",
	.mpc_fullname = PORT_NAME " built-in Mobile File Integrity",
	.mpc_ops = &sweet_amfi_mac_ops,
};

static mac_policy_handle_t sweet_amfi_mac_handle;

#if defined(ARM64_BOARD_CONFIG_A5XELTE)
/*
 * dyld asks __mac_syscall("AMFI", 0x5a, {u64 in_flags; u64 *out_flags})
 * (amfi_check_dyld_policy_self) which DYLD_* variables to honour, and on
 * iOS honours none when the call fails. Answer it, so the d2senv boot-arg
 * (kern_exec.c) can insert a library: allow @-paths, path and fallback
 * variables, print variables, failed insertion (a broken library must not
 * stop the program) and interposing; not a custom shared cache.
 */
#define DYLD_ALLOW_AT_PATH		0x01ull
#define DYLD_ALLOW_PATH_VARS		0x02ull
#define DYLD_ALLOW_FALLBACK_PATHS	0x08ull
#define DYLD_ALLOW_PRINT_VARS		0x10ull
#define DYLD_ALLOW_FAILED_INSERTION	0x20ull
#define DYLD_ALLOW_INTERPOSING		0x40ull
#define AMFI_OP_DYLD_POLICY_SELF	0x5a
#define AMFI_OP_QUERY_BOOTARG_STATE	0x60

static int d2s_amfi_0x60_logged;

static int
d2s_amfi_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call == AMFI_OP_QUERY_BOOTARG_STATE) {
		if (d2s_amfi_0x60_logged < 16) {
			char pname[32];
			proc_name(proc_pid(p), pname, sizeof(pname));
			d2s_amfi_0x60_logged++;
			printf(PORT_NAME " AMFI: %s op 0x60 -> 0x86\n", pname);
		}
		uint64_t state = 0x86ull;
		if (arg == 0) {
			return EFAULT;
		}
		return copyout(&state, arg, sizeof(state));
	}
	if (call != AMFI_OP_DYLD_POLICY_SELF) {
		return ENOPOLICY;
	}
	uint64_t a[2];
	uint64_t allow = DYLD_ALLOW_AT_PATH | DYLD_ALLOW_PATH_VARS | DYLD_ALLOW_FALLBACK_PATHS |
	    DYLD_ALLOW_PRINT_VARS | DYLD_ALLOW_FAILED_INSERTION | DYLD_ALLOW_INTERPOSING;
	if (copyin(arg, a, sizeof(a)) != 0 || a[1] == 0) {
		return EFAULT;
	}
	return copyout(&allow, (user_addr_t)a[1], sizeof(allow));
}

static const struct mac_policy_ops d2s_amfi_dyld_ops = {
	.mpo_policy_syscall = d2s_amfi_syscall,
};

static struct mac_policy_conf d2s_amfi_dyld_conf = {
	.mpc_name = "AMFI",		/* __mac_syscall finds policies by name */
	.mpc_fullname = PORT_NAME " dyld policy answer",
	.mpc_ops = &d2s_amfi_dyld_ops,
};

static mac_policy_handle_t d2s_amfi_dyld_handle;
#endif

/* Called from bsd_init once MAC policies can register, before any exec. */
void sweet_amfi_policy_register(void);

void
sweet_amfi_policy_register(void)
{
	int error = mac_policy_register(&sweet_amfi_mac_conf, &sweet_amfi_mac_handle, NULL);
	printf(PORT_NAME " AMFI: platform binary policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
#if defined(ARM64_BOARD_CONFIG_A5XELTE)
	error = mac_policy_register(&d2s_amfi_dyld_conf, &d2s_amfi_dyld_handle, NULL);
	printf(PORT_NAME " AMFI: dyld policy answer %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
#endif
	error = mac_policy_register(&sweet_sandbox_mac_conf, &sweet_sandbox_mac_handle, NULL);
	printf(PORT_NAME " Sandbox: permissive policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
}
#endif /* SWEET || A5XELTE */

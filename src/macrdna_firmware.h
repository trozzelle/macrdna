/*
 * macrdna: macrdna_firmware.h
 *
 * External AMD GPU firmware directory resolution and runtime loader.
 *
 * Keeps proprietary linux-firmware microcode blobs (LICENSE.amdgpu) out of the
 * statically linked macrdnad executable (EMBED_FIRMWARE=0 in mk/macrdna_lib.mk)
 * and loads amdgpu .bin images from disk into mac_linuxgpu's fw_table_adopt()
 * before amdgpu_pci_probe().
 */
#ifndef MACRDNA_FIRMWARE_H
#define MACRDNA_FIRMWARE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_FW_MIN_BYTES 16u
#define MACRDNA_FW_MAX_BYTES (32u * 1024u * 1024u)
#define MACRDNA_FW_MAX_DEPTH 4u

typedef int (*macrdna_fw_adopt_fn)(const char *name, uint8_t *blob, size_t size);

struct macrdna_firmware_load_stats {
	size_t loaded;
	size_t skipped;
	int    errs;
	char   resolved_dir[1024];
};

/*
 * Resolve the amdgpu firmware directory (a directory containing .bin files):
 *   1. override_dir (if non-empty) — accepts <dir> containing .bin files or <dir>/amdgpu.
 *      If explicitly set and invalid, fails fast without falling through.
 *   2. env_dir ($MACRDNA_FW_DIR, if override_dir is NULL/empty) — same rule.
 *   3. User-installed firmware directory (if present and containing .bin files):
 *        - $XDG_DATA_HOME/macrdna/firmware/amdgpu (when XDG_DATA_HOME is absolute)
 *        - $HOME/.local/share/macrdna/firmware/amdgpu (otherwise)
 *   4. exe_dir-relative candidates (never probes CWD):
 *        - <prefix>/libexec/macrdna -> <prefix>/share/macrdna/firmware/amdgpu
 *        - <prefix>/bin            -> <prefix>/share/macrdna/firmware/amdgpu
 *        - <repo>/build            -> <repo>/third_party/mac_linuxgpu/build/firmware/amdgpu
 *        - <repo>/build/<subdir>   -> <repo>/third_party/mac_linuxgpu/build/firmware/amdgpu
 *
 * When exe_dir is NULL, resolves the current executable's directory via
 * _NSGetExecutablePath() + realpath().
 *
 * Returns 0 on success (writing the resolved path into out_dir), or negative
 * errno (-EINVAL, -ENOENT, -ENAMETOOLONG).
 */
int macrdna_firmware_resolve_dir(const char *override_dir,
				const char *env_dir,
				const char *exe_dir,
				char *out_dir,
				size_t out_dir_sz);

/*
 * Compute the user-level amdgpu firmware directory path:
 *   $XDG_DATA_HOME/macrdna/firmware/amdgpu (if XDG_DATA_HOME is absolute), else
 *   $HOME/.local/share/macrdna/firmware/amdgpu (if HOME is absolute).
 * Does not require the directory to exist yet.
 * Returns 0 on success, -EINVAL on bad arguments, -ENOENT if neither env var
 * yields an absolute path, or -ENAMETOOLONG if out_dir_sz is insufficient.
 */
int macrdna_firmware_user_dir(char *out_dir, size_t out_dir_sz);

/*
 * Load all regular .bin files under amdgpu_dir into adopt_fn under the
 * upstream request_firmware() name "amdgpu/<relpath>".
 *
 * Skips dotfiles, symlinks, non-regular entries, and non-.bin files
 * (e.g., LICENSE.amdgpu, WHENCE). Rejects .bin files outside
 * [MACRDNA_FW_MIN_BYTES, MACRDNA_FW_MAX_BYTES] (incrementing stats->errs).
 *
 * Ownership: transfers malloc()'d blob to adopt_fn; frees blob and increments
 * stats->errs if adopt_fn returns non-zero.
 *
 * Returns 0 when loaded > 0 and errs == 0, -ENOENT when amdgpu_dir cannot be
 * opened or yields 0 loadable .bin files, -EIO when one or more .bin files
 * failed to read/validate/adopt, or -EINVAL on invalid arguments.
 */
int macrdna_firmware_load_dir(const char *amdgpu_dir,
			     macrdna_fw_adopt_fn adopt_fn,
			     struct macrdna_firmware_load_stats *stats_out);

/* Resolve directory (using override_dir, then getenv("MACRDNA_FW_DIR"),
 * then exe-relative defaults) and load all .bin images into adopt_fn. */
int macrdna_firmware_load_default(const char *override_dir,
				 macrdna_fw_adopt_fn adopt_fn,
				 struct macrdna_firmware_load_stats *stats_out);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_FIRMWARE_H */

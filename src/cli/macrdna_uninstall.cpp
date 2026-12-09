/*
 * macrdna CLI: src/cli/macrdna_uninstall.cpp
 */

#include "cli/macrdna_uninstall.h"
#include "cli/macrdna_service.h"
#include "cli/json.h"
#include <algorithm>
#include <sstream>

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace macrdna::cli {
namespace {

constexpr const char *kMacosPkgId     = "com.macrdna.pkg.core";
constexpr const char *kMacosPkgPrefix = "/opt/macrdna";
constexpr const char *kMacosPathsFile = "/etc/paths.d/macrdna";

void print_uninstall_usage(FILE *out)
{
	std::fprintf(
		out,
		"Usage: macrdna uninstall [options]\n"
		"\n"
		"Remove macrdna cleanly for the current installation method (.pkg, Homebrew, or "
		"prefix):\n"
		"  - Stops and removes the com.macrdna.macrdnad LaunchAgent\n"
		"  - Removes /opt/macrdna, /etc/paths.d/macrdna, and the pkgutil receipt (for .pkg "
		"installs)\n"
		"  - Or removes the installed prefix and its ~/.local/bin symlink (for install.sh "
		"installs)\n"
		"  - Leaves stock TinyGPU.app untouched (DriverKit extensions must be disabled in "
		"System Settings)\n"
		"\n"
		"Options:\n"
		"  -y, --yes      Skip confirmation prompt (required in non-interactive shells)\n"
		"  --purge        Also remove ~/.config/macrdna, ~/.cache/macrdna, "
		"~/.local/share/macrdna, and ~/Library/Logs/macrdna\n"
		"  --dry-run      Print planned removal actions without modifying the system\n"
		"  -h, --help     Show this help\n");
}

std::string strip_trailing_slashes(std::string s)
{
	while (s.size() > 1u && s.back() == '/')
		s.pop_back();
	return s;
}

std::string parent_dir(const std::string &path)
{
	std::string p = strip_trailing_slashes(path);
	if (p.empty() || p == "/")
		return "/";
	size_t slash = p.rfind('/');
	if (slash == std::string::npos)
		return ".";
	if (slash == 0u)
		return "/";
	return p.substr(0u, slash);
}

bool default_path_exists(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::lstat(path.c_str(), &st) == 0;
}

bool default_is_dir_writable(const std::string &path)
{
	return !path.empty() && ::access(path.c_str(), W_OK | X_OK) == 0;
}

int run_subprocess_quiet(const std::vector<std::string> &argv)
{
	if (argv.empty())
		return -EINVAL;
	pid_t pid = ::fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		int devnull = ::open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			::dup2(devnull, STDOUT_FILENO);
			::dup2(devnull, STDERR_FILENO);
			::close(devnull);
		}
		std::vector<char *> cargv;
		cargv.reserve(argv.size() + 1u);
		for (const auto &s : argv)
			cargv.push_back(const_cast<char *>(s.c_str()));
		cargv.push_back(nullptr);
		::execvp(cargv[0], cargv.data());
		_exit(127);
	}
	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128;
}

int run_subprocess_inherit(const std::vector<std::string> &argv)
{
	if (argv.empty())
		return -EINVAL;
	pid_t pid = ::fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		std::vector<char *> cargv;
		cargv.reserve(argv.size() + 1u);
		for (const auto &s : argv)
			cargv.push_back(const_cast<char *>(s.c_str()));
		cargv.push_back(nullptr);
		::execvp(cargv[0], cargv.data());
		_exit(127);
	}
	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128;
}

bool default_pkg_receipt_exists(const std::string &pkg_id)
{
	return run_subprocess_quiet({"/usr/sbin/pkgutil", "--pkg-info", pkg_id}) == 0;
}

/* Recursively remove a file or directory tree without following symlinks. */
int remove_path_tree_nofollow(const std::string &path)
{
	struct stat st{};
	if (::lstat(path.c_str(), &st) != 0) {
		if (errno == ENOENT)
			return 0;
		return -errno;
	}
	if (!S_ISDIR(st.st_mode)) {
		if (::unlink(path.c_str()) != 0 && errno != ENOENT)
			return -errno;
		return 0;
	}
	if ((st.st_mode & (S_IWUSR | S_IXUSR)) != (S_IWUSR | S_IXUSR))
		(void)::chmod(path.c_str(), (st.st_mode & 07777u) | S_IWUSR | S_IXUSR);
	DIR *dp = ::opendir(path.c_str());
	if (!dp) {
		if (errno == ENOENT)
			return 0;
		return -errno;
	}
	int rc = 0;
	while (struct dirent *ent = ::readdir(dp)) {
		const char *name = ent->d_name;
		if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
			continue;
		rc = remove_path_tree_nofollow(path + "/" + name);
		if (rc != 0)
			break;
	}
	::closedir(dp);
	if (rc != 0)
		return rc;
	if (::rmdir(path.c_str()) != 0 && errno != ENOENT)
		return -errno;
	return 0;
}

int default_unlink_file(const std::string &path)
{
	if (::unlink(path.c_str()) != 0 && errno != ENOENT)
		return -errno;
	return 0;
}

std::string default_read_symlink(const std::string &path)
{
	char buf[PATH_MAX];
	ssize_t n = ::readlink(path.c_str(), buf, sizeof(buf) - 1u);
	if (n <= 0)
		return {};
	buf[n] = '\0';
	return std::string(buf);
}

std::string default_home_dir()
{
	const char *h = std::getenv("HOME");
	return (h && h[0] != '\0') ? strip_trailing_slashes(std::string(h)) : std::string{};
}

bool default_confirm(const std::string &prompt, bool default_yes)
{
	std::fprintf(stdout, "%s [%s]: ", prompt.c_str(), default_yes ? "Y/n" : "y/N");
	std::fflush(stdout);
	std::string line;
	if (!std::getline(std::cin, line))
		return false;
	size_t i = 0u;
	while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])))
		++i;
	if (i >= line.size())
		return default_yes;
	char c = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
	if (c == 'y')
		return true;
	return false;
}

bool path_starts_with_prefix(const std::string &path, const std::string &prefix)
{
	const std::string p = strip_trailing_slashes(path);
	const std::string pre = strip_trailing_slashes(prefix);
	if (pre.empty() || p.size() < pre.size())
		return false;
	if (p.compare(0u, pre.size(), pre) != 0)
		return false;
	return p.size() == pre.size() || p[pre.size()] == '/';
}

void print_tinygpu_note(FILE *out)
{
	std::fprintf(
		out,
		"\nNote: TinyGPU.app is a system DriverKit extension and is not removed automatically.\n"
		"To remove TinyGPU.app as well:\n"
		"  1. Disable TinyGPU in System Settings > General > Login Items & Extensions > Driver Extensions.\n"
		"  2. Quit TinyGPU and move /Applications/TinyGPU.app to the Trash.\n");
}

std::vector<std::string> user_purge_dirs(const std::string &home)
{
	if (home.empty() || home[0] != '/' || home == "/")
		return {};
	return {
		home + "/.config/macrdna",
		home + "/.cache/macrdna",
		home + "/.local/share/macrdna",
		home + "/Library/Logs/macrdna",
	};
}

} /* namespace */

int parse_uninstall_args(const std::vector<std::string> &args,
			 UninstallOptions &opts,
			 std::string &err)
{
	err.clear();
	for (const auto &a : args) {
		if (a == "-h" || a == "--help") {
			opts.show_help = true;
			return 0;
		}
		if (a == "-y" || a == "--yes") {
			opts.assume_yes = true;
			continue;
		}
		if (a == "--purge") {
			opts.purge = true;
			continue;
		}
		if (a == "--dry-run") {
			opts.dry_run = true;
			continue;
		}
		err = "unknown option: " + a;
		return -EINVAL;
	}
	return 0;
}

InstallOrigin detect_install_origin(const InstallPaths &paths,
				    const UninstallHooks &hooks)
{
	if (paths.mode != LayoutMode::Installed)
		return InstallOrigin::InTree;

	const std::string root = strip_trailing_slashes(paths.root);
	if (root.find("/Cellar/macrdna/") != std::string::npos)
		return InstallOrigin::Homebrew;

	if (root == kMacosPkgPrefix && hooks.pkg_receipt_exists &&
	    hooks.pkg_receipt_exists(kMacosPkgId)) {
		return InstallOrigin::MacosPkg;
	}
	return InstallOrigin::Prefix;
}

std::vector<std::string> split_path_components(const std::string &path)
{
	std::vector<std::string> parts;
	size_t i = 0u;
	while (i < path.size()) {
		while (i < path.size() && path[i] == '/')
			++i;
		size_t start = i;
		while (i < path.size() && path[i] != '/')
			++i;
		if (i > start)
			parts.push_back(path.substr(start, i - start));
	}
	return parts;
}

std::string normalize_lexical_absolute(const std::string &abs_path)
{
	if (abs_path.empty() || abs_path[0] != '/')
		return {};
	std::vector<std::string> stack;
	for (const auto &seg : split_path_components(abs_path)) {
		if (seg == ".")
			continue;
		if (seg == "..") {
			if (!stack.empty())
				stack.pop_back();
			continue;
		}
		stack.push_back(seg);
	}
	if (stack.empty())
		return "/";
	std::string out;
	for (const auto &seg : stack) {
		out.push_back('/');
		out += seg;
	}
	return out;
}

std::string resolve_symlink_target(const std::string &link_path, const std::string &target)
{
	if (target.empty())
		return {};
	if (target[0] == '/')
		return normalize_lexical_absolute(target);
	return normalize_lexical_absolute(parent_dir(link_path) + "/" + target);
}

bool is_safe_uninstall_prefix(const std::string &prefix, const std::string &home)
{
	if (prefix.empty() || prefix[0] != '/')
		return false;

	/* Reject any literal '.' or '..' traversal segment before normalization. */
	const std::vector<std::string> parts = split_path_components(prefix);
	if (parts.empty())
		return false;
	for (const auto &seg : parts) {
		if (seg == "." || seg == "..")
			return false;
	}

	std::string p;
	for (const auto &seg : parts) {
		p.push_back('/');
		p += seg;
	}

	/* Reject protected system subtrees (exact or any descendant). */
	static const char *const kProtectedSubtrees[] = {
		"/System", "/Library", "/Applications", "/bin", "/sbin",
		"/usr/bin", "/usr/sbin", "/usr/lib", "/etc", "/private/etc",
		"/dev", "/Volumes",
	};
	for (const char *sub : kProtectedSubtrees) {
		if (path_starts_with_prefix(p, sub))
			return false;
	}

	/* Reject protected exact top-level roots. */
	static const char *const kProtectedExact[] = {
		"/", "/opt", "/usr", "/usr/local", "/opt/homebrew",
		"/Users", "/private", "/tmp", "/var",
	};
	for (const char *prot : kProtectedExact) {
		if (p == prot)
			return false;
	}

	static const char *const kProtectedUserDirs[] = {
		"Desktop", "Documents", "Downloads", "Library", "Applications",
		"Movies", "Music", "Pictures", "Public", ".local",
	};

	/* Reject /Users/<user> and standard macOS user folders under any /Users/<user>. */
	if (parts[0] == "Users") {
		if (parts.size() <= 2u)
			return false;
		if (parts.size() == 3u) {
			for (const char *ud : kProtectedUserDirs) {
				if (parts[2] == ud)
					return false;
			}
		}
		if (parts.size() == 4u && parts[2] == ".local" && parts[3] == "bin")
			return false;
	}

	/* Also protect standard folders relative to custom $HOME outside /Users. */
	const std::string norm_home = normalize_lexical_absolute(home);
	if (!norm_home.empty() && norm_home != "/") {
		if (p == norm_home || p == norm_home + "/.local" || p == norm_home + "/.local/bin")
			return false;
		for (const char *ud : kProtectedUserDirs) {
			if (p == norm_home + "/" + ud)
				return false;
		}
	}
	return true;
}

namespace {

int read_small_nofollow_file(const std::string &path, std::string &out)
{
	out.clear();
	int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	struct stat st{};
	if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 65536) {
		::close(fd);
		return -EINVAL;
	}
	out.reserve(static_cast<size_t>(st.st_size));
	char buf[4096];
	for (;;) {
		ssize_t n = ::read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			::close(fd);
			out.clear();
			return -errno;
		}
		if (n == 0)
			break;
		if (out.size() + static_cast<size_t>(n) > 65536u) {
			::close(fd);
			out.clear();
			return -EFBIG;
		}
		out.append(buf, static_cast<size_t>(n));
	}
	::close(fd);
	return 0;
}

bool dir_contains_only_entry(const std::string &dir_path, const std::string &entry_name)
{
	DIR *dp = ::opendir(dir_path.c_str());
	if (!dp)
		return false;
	bool saw_target = false;
	bool saw_other  = false;
	while (struct dirent *ent = ::readdir(dp)) {
		const char *n = ent->d_name;
		if (std::strcmp(n, ".") == 0 || std::strcmp(n, "..") == 0)
			continue;
		if (entry_name == n)
			saw_target = true;
		else
			saw_other = true;
	}
	::closedir(dp);
	return saw_target && !saw_other;
}

bool pc_file_matches_prefix(const std::string &content, const std::string &prefix)
{
	const std::string want = "prefix=" + strip_trailing_slashes(prefix);
	std::istringstream iss(content);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line == want)
			return true;
	}
	return false;
}

} /* namespace */

std::vector<std::string> collect_owned_pkg_registrations(const std::string &prefix,
							 const std::string &sys_root)
{
	std::vector<std::string> out;
	const std::string pref = strip_trailing_slashes(prefix);
	if (pref.empty() || pref[0] != '/')
		return out;

	const std::string base = sys_root.empty() ? std::string{} : strip_trailing_slashes(sys_root);
	auto on_disk = [&](const std::string &logical) {
		return base.empty() ? logical : (base + logical);
	};

	/* 1. /usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json */
	{
		const std::string logical = "/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json";
		std::string raw;
		JsonValue root;
		if (read_small_nofollow_file(on_disk(logical), raw) == 0 &&
		    json_parse(raw, root) == 0 && root.is_object()) {
			const JsonValue *icd = root.find("ICD");
			const JsonValue *lp  = (icd && icd->is_object()) ? icd->find("library_path") : nullptr;
			if (lp && lp->is_string() && path_starts_with_prefix(lp->as_string(), pref))
				out.push_back(logical);
		}
	}

	/* 2. /usr/local/lib/pkgconfig/macrdna-*.pc */
	{
		const std::string pc_dir_logical = "/usr/local/lib/pkgconfig";
		DIR *dp = ::opendir(on_disk(pc_dir_logical).c_str());
		if (dp) {
			std::vector<std::string> names;
			while (struct dirent *ent = ::readdir(dp)) {
				std::string n = ent->d_name;
				if (n.size() > 11u &&
				    n.compare(0u, 8u, "macrdna-") == 0 &&
				    n.compare(n.size() - 3u, 3u, ".pc") == 0) {
					names.push_back(std::move(n));
				}
			}
			::closedir(dp);
			std::sort(names.begin(), names.end());
			for (const auto &n : names) {
				const std::string logical = pc_dir_logical + "/" + n;
				std::string raw;
				if (read_small_nofollow_file(on_disk(logical), raw) == 0 &&
				    pc_file_matches_prefix(raw, pref)) {
					out.push_back(logical);
				}
			}
		}
	}

	/* 3. /usr/local/lib/cmake/macrdna/macrdnaConfig.cmake */
	{
		const std::string dir_logical  = "/usr/local/lib/cmake/macrdna";
		const std::string link_logical = dir_logical + "/macrdnaConfig.cmake";
		const std::string link_disk    = on_disk(link_logical);
		struct stat st{};
		if (::lstat(link_disk.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
			const std::string target   = default_read_symlink(link_disk);
			const std::string resolved = resolve_symlink_target(link_logical, target);
			if (!resolved.empty() && path_starts_with_prefix(resolved, pref)) {
				if (dir_contains_only_entry(on_disk(dir_logical), "macrdnaConfig.cmake"))
					out.push_back(dir_logical);
				else
					out.push_back(link_logical);
			}
		}
	}

	/* 4. /Library/Application Support/macrdna/sdk.json */
	{
		const std::string dir_logical = "/Library/Application Support/macrdna";
		const std::string sdk_logical = dir_logical + "/sdk.json";
		std::string raw;
		JsonValue root;
		if (read_small_nofollow_file(on_disk(sdk_logical), raw) == 0 &&
		    json_parse(raw, root) == 0 && root.is_object()) {
			const JsonValue *p = root.find("prefix");
			if (p && p->is_string() && strip_trailing_slashes(p->as_string()) == pref) {
				if (dir_contains_only_entry(on_disk(dir_logical), "sdk.json"))
					out.push_back(dir_logical);
				else
					out.push_back(sdk_logical);
			}
		}
	}

	return out;
}

UninstallHooks make_default_uninstall_hooks()
{
	UninstallHooks h;
	h.is_stdin_tty       = []() { return ::isatty(STDIN_FILENO) != 0; };
	h.confirm            = default_confirm;
	h.path_exists        = default_path_exists;
	h.is_dir_writable    = default_is_dir_writable;
	h.pkg_receipt_exists = default_pkg_receipt_exists;
	h.uninstall_service  = [](const InstallPaths &paths) {
		return cmd_service(paths, {"uninstall"});
	};
	h.run_cmd            = run_subprocess_inherit;
	h.remove_path_tree   = remove_path_tree_nofollow;
	h.unlink_file        = default_unlink_file;
	h.read_symlink       = default_read_symlink;
	h.home_dir           = default_home_dir;
	h.effective_uid      = []() { return static_cast<uint32_t>(::geteuid()); };
	h.is_under_sudo      = []() {
		const char *suid = std::getenv("SUDO_UID");
		return suid != nullptr && suid[0] != '\0';
	};
	h.sdk_env            = make_default_sdk_registration_env;
	h.collect_pkg_registrations = [](const std::string &prefix) {
		return collect_owned_pkg_registrations(prefix, {});
	};
	h.out                = stdout;
	h.err                = stderr;
	return h;
}

UninstallResult run_uninstall(const InstallPaths &paths,
			      const UninstallOptions &opts,
			      const UninstallHooks &hooks)
{
	UninstallResult res;
	FILE *out = hooks.out ? hooks.out : stdout;
	FILE *err = hooks.err ? hooks.err : stderr;
	const std::string root = strip_trailing_slashes(paths.root);
	const std::string home = hooks.home_dir ? hooks.home_dir() : std::string{};
	res.origin = detect_install_origin(paths, hooks);
	const uint32_t euid = hooks.effective_uid ? hooks.effective_uid() : 501u;
	const bool under_sudo = hooks.is_under_sudo ? hooks.is_under_sudo() : false;
	if (euid == 0u && under_sudo) {
		std::fprintf(
			err,
			"macrdna uninstall: do not run with sudo.\n"
			"  Run 'macrdna uninstall' as your normal user so your LaunchAgent and user directories\n"
			"  are cleaned up properly (macrdna will prompt for sudo only when system removal needs it).\n");
		res.exit_code = 1;
		return res;
	}

	if (res.origin == InstallOrigin::InTree) {
		std::fprintf(
			err,
			"macrdna uninstall: running from an in-tree source checkout (%s).\n"
			"  Run 'make clean' to remove local build outputs, or invoke an installed 'macrdna' binary.\n",
			root.c_str());
		res.exit_code = 1;
		return res;
	}

	if (res.origin == InstallOrigin::Homebrew) {
		std::fprintf(
			out,
			"Detected Homebrew installation (%s).\n"
			"Uninstall macrdna via Homebrew:\n"
			"  macrdna service uninstall\n"
			"  brew uninstall macrdna\n",
			root.c_str());
		if (opts.purge) {
			std::fprintf(out, "To also remove user config, cache, firmware, and logs:\n"
			                  "  rm -rf ~/.config/macrdna ~/.cache/macrdna "
			                  "~/.local/share/macrdna ~/Library/Logs/macrdna\n");
		}
		print_tinygpu_note(out);
		res.exit_code = 0;
		return res;
	}

	if (!is_safe_uninstall_prefix(root, home)) {
		std::fprintf(err,
			     "macrdna uninstall: refusing to remove unsafe prefix path: %s\n",
			     root.c_str());
		res.exit_code = 1;
		return res;
	}

	/* Verify macrdna marker inside prefix before deleting anything. */
	const bool has_marker =
		hooks.path_exists &&
		(hooks.path_exists(root + "/libexec/macrdna/macrdnad") ||
		 hooks.path_exists(root + "/share/macrdna/install.json"));
	if (!has_marker) {
		std::fprintf(err,
			     "macrdna uninstall: %s does not look like a macrdna installation prefix; refusing to remove.\n",
			     root.c_str());
		res.exit_code = 1;
		return res;
	}

	/* Collect symlinks under ~/.local/bin that point inside root (for Prefix installs). */
	std::vector<std::string> symlinks_to_remove;
	if (res.origin == InstallOrigin::Prefix && !home.empty() && hooks.read_symlink) {
		for (const char *name : {"macrdna", "macrdna-stat", "macrdna-hipcc"}) {
			const std::string link = home + "/.local/bin/" + name;
			const std::string raw_target = hooks.read_symlink(link);
			const std::string resolved = resolve_symlink_target(link, raw_target);
			if (!resolved.empty() && path_starts_with_prefix(resolved, root))
				symlinks_to_remove.push_back(link);
		}
	}

	const std::vector<std::string> purge_dirs = opts.purge ? user_purge_dirs(home) : std::vector<std::string>{};
	SdkRegistrationEnv senv;
	if (hooks.sdk_env) {
		senv = hooks.sdk_env();
	} else if (!home.empty()) {
		senv.home_dir = home;
	}
	const SdkDiscoveryStatus disc_before =
		!senv.home_dir.empty() ? inspect_sdk_discovery(paths, senv) : SdkDiscoveryStatus{};
	const std::vector<std::string> pkg_regs =
		(res.origin == InstallOrigin::MacosPkg && hooks.collect_pkg_registrations)
			? hooks.collect_pkg_registrations(kMacosPkgPrefix)
			: std::vector<std::string>{};


	const bool needs_sudo =
		(euid != 0u) &&
		((res.origin == InstallOrigin::MacosPkg) ||
		 !(hooks.is_dir_writable && hooks.is_dir_writable(parent_dir(root))));

	std::fprintf(out, "macrdna uninstall (%s):\n",
		     res.origin == InstallOrigin::MacosPkg ? "macOS .pkg" : "prefix install");
	std::fprintf(out, "  1. Stop and remove com.macrdna.macrdnad LaunchAgent (if installed)\n");
	if (disc_before.user_icd_matches_prefix || (!disc_before.user_sdk_json.empty() && disc_before.sdk_json_matches_prefix))
		std::fprintf(out, "  - Unregister user SDK/Vulkan discovery files for %s\n", root.c_str());
	if (res.origin == InstallOrigin::MacosPkg) {
		std::fprintf(out, "  2. Remove %s and %s%s\n", kMacosPkgPrefix, kMacosPathsFile,
			     needs_sudo ? " (sudo required)" : "");
		for (const auto &reg : pkg_regs)
			std::fprintf(out, "  - Remove .pkg registration %s\n", reg.c_str());
		std::fprintf(out, "  3. Forget macOS installer receipt (%s)\n", kMacosPkgId);
	} else {
		for (const auto &link : symlinks_to_remove)
			std::fprintf(out, "  - Remove symlink %s\n", link.c_str());
		std::fprintf(out, "  2. Remove %s%s\n", root.c_str(), needs_sudo ? " (sudo required)" : "");
	}
	if (!purge_dirs.empty()) {
		std::fprintf(out, "  - Purge user data:");
		for (const auto &d : purge_dirs)
			std::fprintf(out, " %s", d.c_str());
		std::fprintf(out, "\n");
	}

	if (opts.dry_run) {
		std::fprintf(out, "\nDry run — no files were modified.\n");
		print_tinygpu_note(out);
		res.exit_code = 0;
		return res;
	}

	const bool is_tty = hooks.is_stdin_tty ? hooks.is_stdin_tty() : false;
	if (!opts.assume_yes) {
		if (!is_tty) {
			std::fprintf(err,
				     "macrdna uninstall: non-interactive terminal; pass --yes to confirm or --dry-run to preview.\n");
			res.exit_code = 1;
			return res;
		}
		const bool ok = hooks.confirm ? hooks.confirm("Proceed with uninstall?", false) : false;
		if (!ok) {
			std::fprintf(out, "Uninstall cancelled.\n");
			res.exit_code = 0;
			return res;
		}
	}

	/* Step 1: Stop & remove LaunchAgent as current user before removing binaries. */
	if (hooks.uninstall_service) {
		int svc_rc = hooks.uninstall_service(paths);
		if (svc_rc == 0) {
			res.service_removed = true;
		} else {
			std::fprintf(err,
				     "macrdna uninstall: warning: 'macrdna service uninstall' returned %d; continuing.\n",
				     svc_rc);
		}
	}

	/* Step 1b: Remove user SDK/Vulkan registrations before removing prefix. */
	if (!senv.home_dir.empty()) {
		SdkRegisterResult ures = unregister_sdk(paths, SdkRegisterOptions{}, senv);
		if (ures.sdk_json_removed || ures.user_icd_removed)
			res.registrations_removed = true;
	}

	/* Step 2: Remove prefix (and .pkg paths.d / receipt, or ~/.local/bin symlinks). */
	if (res.origin == InstallOrigin::MacosPkg) {
		if (!hooks.run_cmd) {
			std::fprintf(err, "macrdna uninstall: command runner unavailable.\n");
			res.exit_code = 1;
			return res;
		}
		std::vector<std::string> rm_argv;
		if (needs_sudo)
			rm_argv.push_back("/usr/bin/sudo");
		rm_argv.insert(rm_argv.end(), {"/bin/rm", "-rf", "--", kMacosPkgPrefix, kMacosPathsFile});
		for (const auto &reg : pkg_regs)
			rm_argv.push_back(reg);
		int rm_rc = hooks.run_cmd(rm_argv);
		if (rm_rc != 0) {
			std::fprintf(err, "macrdna uninstall: failed to remove %s / %s (exit %d).\n",
				     kMacosPkgPrefix, kMacosPathsFile, rm_rc);
			res.exit_code = 1;
			return res;
		}
		res.prefix_removed = true;
		if (!pkg_regs.empty())
			res.registrations_removed = true;

		std::vector<std::string> fg_argv;
		if (needs_sudo)
			fg_argv.push_back("/usr/bin/sudo");
		fg_argv.insert(fg_argv.end(), {"/usr/sbin/pkgutil", "--forget", kMacosPkgId});
		int fg_rc = hooks.run_cmd(fg_argv);
		if (fg_rc != 0) {
			std::fprintf(err,
				     "macrdna uninstall: warning: pkgutil --forget %s returned %d.\n",
				     kMacosPkgId, fg_rc);
		} else {
			res.pkg_forgotten = true;
		}
	} else {
		for (const auto &link : symlinks_to_remove) {
			if (hooks.unlink_file) {
				int urc = hooks.unlink_file(link);
				if (urc != 0) {
					std::fprintf(err,
						     "macrdna uninstall: warning: failed to remove symlink %s (%s).\n",
						     link.c_str(), std::strerror(-urc));
				}
			}
		}

		int rm_rc = 0;
		if (needs_sudo) {
			rm_rc = hooks.run_cmd ? hooks.run_cmd({"/usr/bin/sudo", "/bin/rm", "-rf", "--", root}) : -ENOSYS;
		} else {
			rm_rc = hooks.remove_path_tree ? hooks.remove_path_tree(root) : -ENOSYS;
		}
		if (rm_rc != 0) {
			std::fprintf(err, "macrdna uninstall: failed to remove %s (rc=%d).\n", root.c_str(), rm_rc);
			res.exit_code = 1;
			return res;
		}
		res.prefix_removed = true;
	}

	/* Step 3: Optional --purge of user config/cache/logs. */
	if (!purge_dirs.empty() && hooks.remove_path_tree) {
		bool all_ok = true;
		for (const auto &d : purge_dirs) {
			int prc = hooks.remove_path_tree(d);
			if (prc != 0) {
				std::fprintf(err, "macrdna uninstall: warning: failed to remove %s (%s).\n",
					     d.c_str(), std::strerror(-prc));
				all_ok = false;
			}
		}
		res.user_data_purged = all_ok;
	}

	std::fprintf(out, "\nmacrdna has been uninstalled.\n");
	print_tinygpu_note(out);
	res.exit_code = 0;
	return res;
}

int cmd_uninstall(const InstallPaths &paths, const std::vector<std::string> &args)
{
	UninstallOptions opts;
	std::string err;
	if (parse_uninstall_args(args, opts, err) != 0) {
		std::fprintf(stderr, "macrdna uninstall: %s\n", err.c_str());
		print_uninstall_usage(stderr);
		return 2;
	}
	if (opts.show_help) {
		print_uninstall_usage(stdout);
		return 0;
	}
	UninstallHooks hooks = make_default_uninstall_hooks();
	UninstallResult res = run_uninstall(paths, opts, hooks);
	return res.exit_code;
}

} /* namespace macrdna::cli */

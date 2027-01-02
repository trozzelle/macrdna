/*
 * macrdna CLI: src/cli/macrdna_runtime.cpp
 */

#include "cli/macrdna_runtime.h"
#include "cli/json.h"
#include "cli/macrdna_sdk.h"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <dirent.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace macrdna::cli {
namespace {

bool is_discovery_runtime(const std::string &name)
{
	return name == "radv" || name == "hip" || name == "hsa";
}

bool path_exists_file(const std::string &p)
{
	struct stat st{};
	return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string strip_trailing_slashes(std::string s)
{
	while (s.size() > 1u && s.back() == '/')
		s.pop_back();
	return s;
}

std::string parent_dir(const std::string &path)
{
	if (path.empty())
		return {};
	size_t end = path.size();
	while (end > 1u && path[end - 1u] == '/')
		--end;
	size_t slash = path.rfind('/', end - 1u);
	if (slash == std::string::npos)
		return ".";
	if (slash == 0u)
		return "/";
	return path.substr(0u, slash);
}

/* Recursively remove a directory tree without following symlinks. */
int remove_dir_tree_nofollow(const std::string &dir_path, std::string *err)
{
	DIR *dp = ::opendir(dir_path.c_str());
	if (!dp) {
		if (errno == ENOENT)
			return 0;
		int e = errno;
		if (err)
			*err = "opendir failed for " + dir_path + ": " + std::strerror(e);
		return -e;
	}

	int rc = 0;
	while (struct dirent *ent = ::readdir(dp)) {
		const char *name = ent->d_name;
		if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
			continue;
		const std::string child = dir_path + "/" + name;
		struct stat st{};
		if (::lstat(child.c_str(), &st) != 0) {
			if (errno == ENOENT)
				continue;
			rc = -errno;
			if (err)
				*err = "lstat failed for " + child + ": " + std::strerror(-rc);
			break;
		}
		if (S_ISDIR(st.st_mode)) {
			rc = remove_dir_tree_nofollow(child, err);
			if (rc != 0)
				break;
		} else {
			if (::unlink(child.c_str()) != 0 && errno != ENOENT) {
				rc = -errno;
				if (err)
					*err = "unlink failed for " + child + ": " + std::strerror(-rc);
				break;
			}
		}
	}
	::closedir(dp);
	if (rc != 0)
		return rc;

	if (::rmdir(dir_path.c_str()) != 0 && errno != ENOENT) {
		int e = errno;
		if (err)
			*err = "rmdir failed for " + dir_path + ": " + std::strerror(e);
		return -e;
	}
	return 0;
}

void prune_empty_parents(const std::string &prefix_norm, const std::string &removed_path)
{
	std::string cur = parent_dir(removed_path);
	while (!cur.empty() && cur.size() > prefix_norm.size() &&
	       cur.rfind(prefix_norm + "/", 0u) == 0u) {
		if (::rmdir(cur.c_str()) != 0)
			break;
		cur = parent_dir(cur);
	}
}

const RuntimeRecord *find_manifest_runtime(const InstallManifest *manifest, const std::string &name)
{
	if (!manifest)
		return nullptr;
	for (const auto &r : manifest->runtimes) {
		if (r.name == name)
			return &r;
	}
	return nullptr;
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
		std::fprintf(stderr, "macrdna runtime: failed to exec %s: %s\n",
			     cargv[0], std::strerror(errno));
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

/* Runs argv (absolute path) with stdout+stderr merged into *out; returns exit status or -errno. */
int run_subprocess_capture(const std::vector<std::string> &argv, std::string *out)
{
	if (argv.empty())
		return -EINVAL;
	int fds[2];
	if (::pipe(fds) != 0)
		return -errno;
	pid_t pid = ::fork();
	if (pid < 0) {
		int e = errno;
		::close(fds[0]);
		::close(fds[1]);
		return -e;
	}
	if (pid == 0) {
		::close(fds[0]);
		int devnull = ::open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			::dup2(devnull, STDIN_FILENO);
			if (devnull != STDIN_FILENO)
				::close(devnull);
		} else {
			::close(STDIN_FILENO);
		}
		::dup2(fds[1], STDOUT_FILENO);
		::dup2(fds[1], STDERR_FILENO);
		::close(fds[1]);
		std::vector<char *> cargv;
		cargv.reserve(argv.size() + 1u);
		for (const auto &s : argv)
			cargv.push_back(const_cast<char *>(s.c_str()));
		cargv.push_back(nullptr);
		::execv(cargv[0], cargv.data());
		_exit(127);
	}
	::close(fds[1]);
	char buf[4096];
	for (;;) {
		ssize_t n = ::read(fds[0], buf, sizeof(buf));
		if (n > 0) {
			if (out)
				out->append(buf, static_cast<size_t>(n));
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	::close(fds[0]);
	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128;
}

constexpr const char *kTinyGpuBinSuffix = "/Contents/MacOS/TinyGPU";
constexpr const char *kTinyGpuPinnedCommit = "c0d024f9ff0e1dc8fdf217f255da7101d91e8323";
constexpr const char *kTinyGpuZipSha256 = "0c47285e2232643210555cf30ce08289b9e55da261c300e0c82e8448a359a21f";
constexpr const char *kTinyGpuTeamId = "9YG3G8543N";

/*
 * TinyGPU.app bundle path: MACRDNA_TINYGPU_APP (bundle or its executable) or
 * /Applications/TinyGPU.app. Returns "" when MACRDNA_TINYGPU_APP cannot name a
 * bundle: not an absolute path (relative and dash-prefixed values would be
 * parsed as options by the system tools), "/" or the bare executable suffix.
 */
std::string tinygpu_app_path()
{
	const char *env = std::getenv("MACRDNA_TINYGPU_APP");
	if (!env || env[0] == '\0')
		return "/Applications/TinyGPU.app";
	std::string app = env;
	if (app[0] != '/')
		return {};
	while (app.size() > 1u && app.back() == '/')
		app.pop_back();
	const std::string suffix = kTinyGpuBinSuffix;
	if (app == "/" || app == suffix)
		return {};
	if (app.size() > suffix.size() && app.compare(app.size() - suffix.size(), suffix.size(), suffix) == 0)
		app.resize(app.size() - suffix.size());
	return app;
}

bool tinygpu_binary_present(const std::string &app)
{
	return !app.empty() && path_exists_file(app + kTinyGpuBinSuffix);
}

std::string tinygpu_zip_url()
{
	const char *env = std::getenv("MACRDNA_TINYGPU_ZIP_URL");
	if (env && env[0] != '\0')
		return env;
	return std::string("https://github.com/tinygrad/tinygpu_releases/raw/") + kTinyGpuPinnedCommit +
	       "/TinyGPU.zip";
}

/* Lowercase hex SHA-256 of a file; "" on read failure. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
std::string sha256_file_hex(const std::string &path)
{
	int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return {};
	CC_SHA256_CTX ctx;
	CC_SHA256_Init(&ctx);
	std::vector<unsigned char> buf(1u << 16);
	for (;;) {
		ssize_t n = ::read(fd, buf.data(), buf.size());
		if (n > 0) {
			CC_SHA256_Update(&ctx, buf.data(), static_cast<CC_LONG>(n));
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else if (n < 0) {
			::close(fd);
			return {};
		} else {
			break;
		}
	}
	::close(fd);
	unsigned char digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256_Final(digest, &ctx);
	static const char kHex[] = "0123456789abcdef";
	std::string hex;
	hex.reserve(sizeof(digest) * 2u);
	for (unsigned char b : digest) {
		hex.push_back(kHex[b >> 4]);
		hex.push_back(kHex[b & 0xfu]);
	}
	return hex;
}
#pragma clang diagnostic pop

/* Private temp directory removed (without following symlinks) on every exit path. */
class ScopedTempDir {
public:
	ScopedTempDir() = default;
	ScopedTempDir(const ScopedTempDir &) = delete;
	ScopedTempDir &operator=(const ScopedTempDir &) = delete;
	~ScopedTempDir()
	{
		if (!path_.empty()) {
			std::string ignored;
			(void)remove_dir_tree_nofollow(path_, &ignored);
		}
	}

	bool create(const char *prefix_name)
	{
		const char *tmp = std::getenv("TMPDIR");
		std::string base = (tmp && tmp[0] != '\0') ? strip_trailing_slashes(tmp) : std::string("/tmp");
		std::string tmpl = base + "/" + prefix_name + ".XXXXXX";
		std::vector<char> buf(tmpl.begin(), tmpl.end());
		buf.push_back('\0');
		if (!::mkdtemp(buf.data()))
			return false;
		path_ = buf.data();
		return true;
	}
	const std::string &path() const { return path_; }

private:
	std::string path_;
};

/* Nearest existing ancestor (or the path itself) is writable by this user. */
bool nearest_existing_dir_writable(std::string dir)
{
	for (;;) {
		struct stat st{};
		if (::stat(dir.c_str(), &st) == 0)
			return S_ISDIR(st.st_mode) && ::access(dir.c_str(), W_OK) == 0;
		std::string up = parent_dir(dir);
		if (up.empty() || up == dir)
			return false;
		dir = up;
	}
}

/*
 * Install the pinned, unmodified Apple-signed TinyGPU.app (same flow and
 * constants as install.sh). Idempotent when the app executable already exists.
 * The SHA-256 and Team ID are compiled in and never environment-overridable.
 */
int install_tinygpu_runtime(std::string *err)
{
	auto fail = [&](const std::string &msg) {
		if (err)
			*err = msg;
		return 1;
	};

	const std::string app = tinygpu_app_path();
	if (app.empty()) {
		const char *env = std::getenv("MACRDNA_TINYGPU_APP");
		return fail(std::string("MACRDNA_TINYGPU_APP=") + (env ? env : "") + " does not name a TinyGPU.app");
	}
	if (tinygpu_binary_present(app)) {
		std::string cs_out;
		if (run_subprocess_capture({"/usr/bin/codesign", "--verify", "--deep", "--strict", "--", app},
					   &cs_out) != 0) {
			return fail("existing TinyGPU.app at " + app + " failed codesign --verify --deep --strict" +
				    (cs_out.empty() ? std::string{} : ": " + cs_out));
		}
		std::string dv_out;
		bool team_ok = false;
		if (run_subprocess_capture({"/usr/bin/codesign", "-dv", "--verbose=2", "--", app}, &dv_out) == 0) {
			std::istringstream iss(dv_out);
			std::string line;
			const std::string want = std::string("TeamIdentifier=") + kTinyGpuTeamId;
			while (std::getline(iss, line)) {
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line == want) {
					team_ok = true;
					break;
				}
			}
		}
		if (!team_ok) {
			return fail("existing TinyGPU.app at " + app + " does not match Apple TeamIdentifier=" +
				    kTinyGpuTeamId + "; remove it and re-run 'macrdna runtime install tinygpu'");
		}
		std::printf("TinyGPU.app verified at %s (TeamIdentifier=%s)\n", app.c_str(), kTinyGpuTeamId);
		return 0;
	}
	struct stat app_st{};
	if (::lstat(app.c_str(), &app_st) == 0) {
		return fail(app + " exists but has no Contents/MacOS/TinyGPU; remove it and re-run "
				  "'macrdna runtime install tinygpu'");
	}

	ScopedTempDir tmp;
	if (!tmp.create("macrdna-tinygpu"))
		return fail(std::string("failed to create temporary directory: ") + std::strerror(errno));
	const std::string zip_path  = tmp.path() + "/TinyGPU.zip";
	const std::string stage_dir = tmp.path() + "/stage";
	if (::mkdir(stage_dir.c_str(), 0700) != 0)
		return fail(std::string("failed to create staging directory: ") + std::strerror(errno));

	const std::string url = tinygpu_zip_url();
	std::printf("Downloading pinned TinyGPU.zip (%s)...\n", kTinyGpuPinnedCommit);
	std::fflush(stdout);
	{
		std::string out;
		int rc = run_subprocess_capture({"/usr/bin/curl", "-fsSL", "-o", zip_path, "--", url}, &out);
		if (rc != 0)
			return fail("download of " + url + " failed (exit " + std::to_string(rc) + ")" +
				    (out.empty() ? std::string{} : ": " + out));
	}

	std::printf("Verifying TinyGPU.zip SHA-256...\n");
	const std::string actual = sha256_file_hex(zip_path);
	if (actual.empty())
		return fail("could not read downloaded TinyGPU.zip to verify its SHA-256");
	if (actual != kTinyGpuZipSha256) {
		return fail(std::string("TinyGPU.zip SHA-256 mismatch (expected ") + kTinyGpuZipSha256 + ", got " +
			    actual + "); refusing to extract");
	}

	{
		std::string out;
		int rc = run_subprocess_capture({"/usr/bin/ditto", "-xk", "--", zip_path, stage_dir}, &out);
		if (rc != 0)
			return fail("failed to extract TinyGPU.zip (ditto exit " + std::to_string(rc) + ")" +
				    (out.empty() ? std::string{} : ": " + out));
	}
	const std::string staged_app = stage_dir + "/TinyGPU.app";
	struct stat sst{};
	if (::lstat(staged_app.c_str(), &sst) != 0 || !S_ISDIR(sst.st_mode))
		return fail("TinyGPU.zip did not contain TinyGPU.app");
	if (!tinygpu_binary_present(staged_app))
		return fail("TinyGPU.zip's TinyGPU.app has no Contents/MacOS/TinyGPU");

	std::printf("Verifying Apple code signature and TeamIdentifier=%s...\n", kTinyGpuTeamId);
	{
		std::string out;
		int rc = run_subprocess_capture({"/usr/bin/codesign", "--verify", "--deep", "--strict", "--", staged_app},
						&out);
		if (rc != 0)
			return fail("TinyGPU.app failed codesign --verify --deep --strict" +
				    (out.empty() ? std::string{} : ": " + out));
	}
	{
		std::string out;
		int rc = run_subprocess_capture({"/usr/bin/codesign", "-dv", "--verbose=2", "--", staged_app}, &out);
		bool team_ok = false;
		if (rc == 0) {
			std::istringstream iss(out);
			std::string line;
			const std::string want = std::string("TeamIdentifier=") + kTinyGpuTeamId;
			while (std::getline(iss, line)) {
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line == want) {
					team_ok = true;
					break;
				}
			}
		}
		if (!team_ok)
			return fail(std::string("TinyGPU.app TeamIdentifier mismatch (expected ") + kTinyGpuTeamId +
				    "); refusing to install");
	}

	const std::string app_parent = parent_dir(app);
	std::vector<std::string> copy_cmd;
	if (nearest_existing_dir_writable(app_parent)) {
		copy_cmd = {"/usr/bin/ditto", "--", staged_app, app};
	} else {
		std::printf("Copying TinyGPU.app into %s (sudo required)...\n", app_parent.c_str());
		std::fflush(stdout);
		copy_cmd = {"/usr/bin/sudo", "/usr/bin/ditto", "--", staged_app, app};
	}
	{
		/* sudo may prompt: inherit the terminal rather than capturing. */
		int rc = run_subprocess_inherit(copy_cmd);
		if (rc != 0)
			return fail("failed to copy TinyGPU.app to " + app + " (exit " + std::to_string(rc) + ")");
	}
	if (!tinygpu_binary_present(app))
		return fail("copy completed but " + app + kTinyGpuBinSuffix + " is missing");

	std::printf("Activating TinyGPU DriverKit extension...\n");
	std::fflush(stdout);
	const int rc = run_subprocess_inherit({app + kTinyGpuBinSuffix, "install"});
	if (rc == 0) {
		std::printf("TinyGPU DriverKit extension installed and activated\n");
	} else if (rc == 4) {
		std::printf("TinyGPU DriverKit extension requires user approval (exit code 4: needsApproval).\n"
			    "  Approve it in System Settings > General > Login Items & Extensions > Driver Extensions > TinyGPU,\n"
			    "  then re-run 'macrdna doctor' to verify.\n");
	} else {
		std::fprintf(stderr,
			     "macrdna runtime install: TinyGPU install returned exit code %d "
			     "(app installed; check with 'macrdna doctor').\n",
			     rc);
	}
	std::printf("Installed TinyGPU.app at %s\n", app.c_str());
	return 0;
}

constexpr const char *kFirmwarePinnedTag = "20260916";
constexpr const char *kFirmwarePinnedCommit = "ab23307cfe7f9366c819025ca3e4778299bc2db2";
constexpr const char *kFirmwareRepoUrl = "https://gitlab.com/kernel-firmware/linux-firmware.git";
constexpr unsigned int kFirmwareMaxDepth = 4u;

/* Pinned anchor entries from third_party/mac_linuxgpu/firmware/firmware.lock. */
constexpr FirmwareLockEntry kFirmwareLockedEntries[] = {
	{"WHENCE", "9350832c1e9afc35df50fa8b9793b31d60d78ef963152eec903fc0dbc6b4a559", 474322u},
	{"LICENSES/LICENSE.amdgpu",
         "572872598565dc3513470de971a32bf9db301f47afeef3636345eadae33b2eee", 2938u},
	{"amdgpu/gc_12_0_0_imu.bin",
         "aa15e5b3156bffc45e0c50bccbcd364fbd3f958531b695b7487a803d780b8328", 132352u},
	{"amdgpu/gc_12_0_0_me.bin",
         "17487eb283d479ddb6331bc850a623e3f1217907e25aa5acf89602fb3eaeaf94", 463392u},
	{"amdgpu/gc_12_0_0_mec.bin",
         "28b1e5bae440044887bab53a374db7bb971f7cc2780ab2b55c561e19f24d7fac", 455648u},
	{"amdgpu/gc_12_0_0_mes.bin",
         "f8d4abff1de7c7c4be111aba44769e69cdae1819ab34800eb27ae25edd1847db", 636048u},
	{"amdgpu/gc_12_0_0_mes1.bin",
         "0db493cc00ca19b90278284235e4714f15dc2cc49bb86d276feadeb17a5c6c82", 609840u},
	{"amdgpu/gc_12_0_0_pfp.bin",
         "5ec7a4341c22676da98d64cbc8dc5d820f3f13f199ea7e572f4064de406e715c", 354912u},
	{"amdgpu/gc_12_0_0_rlc.bin",
         "6436b582734a413456fff3d3c7195e71cc9e78a7ed31ee21c83ffd6fae1ad186", 150704u},
	{"amdgpu/gc_12_0_0_toc.bin",
         "edad661e1c7bd350a86285513fbdeeb33ca4e80c06f1ea7f37d344ba1e2761dd", 2048u},
	{"amdgpu/gc_12_0_0_uni_mes.bin",
         "ee058438467479d05d3d54ec9b0a592cac50bfa3834e65c6e90bd0e675c087d1", 734432u},
	{"amdgpu/gc_12_0_1_imu.bin",
         "b3b301fb636efc77b63ce4d2ced0f90c851d03c19681852faa45598e6f5773fd", 132352u},
	{"amdgpu/gc_12_0_1_me.bin",
         "f47fc72ade16f6bd67dc798c8668f620fde1acf6d9e9e9e5627164d312687347", 463424u},
	{"amdgpu/gc_12_0_1_mec.bin",
         "b59371dc5185beba02eb2bf53061e2d2dd3792b278bc2199fd51db1b1888677a", 451552u},
	{"amdgpu/gc_12_0_1_mes.bin",
         "306c99718564ff613813b0c15a8e0dd1797488fac01de60702fac0d079c1731d", 643536u},
	{"amdgpu/gc_12_0_1_mes1.bin",
         "b873c0e354b94e6ae10831dd883013689a4fb04259c4cd46a9b9ddef4c29ddd5", 611920u},
	{"amdgpu/gc_12_0_1_pfp.bin",
         "585c0d3aa40378b55d576a667a91209dc72696ea2569b42473d62bc2ff76d60d", 354912u},
	{"amdgpu/gc_12_0_1_rlc.bin",
         "6ba4459532246a5c415d3cb33c9b1248294e48f67b827e2accb292a8d1a5c0ec", 150848u},
	{"amdgpu/gc_12_0_1_toc.bin",
         "edad661e1c7bd350a86285513fbdeeb33ca4e80c06f1ea7f37d344ba1e2761dd", 2048u},
	{"amdgpu/gc_12_0_1_uni_mes.bin",
         "ee058438467479d05d3d54ec9b0a592cac50bfa3834e65c6e90bd0e675c087d1", 734432u},
	{"amdgpu/psp_14_0_0_ta.bin",
         "d54846f099aaa5f4f93c024cc64ce476ff569a2eacc033bee022f25391f9b19c", 254976u},
	{"amdgpu/psp_14_0_0_toc.bin",
         "da82e510ba90b3939656ecd2092870e5eef1c1b71ad2a4b776bc9e57bae1f05f", 2560u},
	{"amdgpu/psp_14_0_2_sos.bin",
         "7b538448b57d4f9dd06b2eea90d4f86a16e65e3027cdecee8db71c2c5f1fa243", 421216u},
	{"amdgpu/psp_14_0_2_ta.bin",
         "81d55b4e59bbb91c95ce4edf546c3870275ef426d0279970c3e7e33e62a68115", 274668u},
	{"amdgpu/psp_14_0_3_sos.bin",
         "28469a0857c813c54a0492423cdf0b0caf757428400036377e19c47e5af62478", 435632u},
	{"amdgpu/psp_14_0_3_sos_kicker.bin",
         "1406eb4c19f2e7a11fa4426736f4f4871e4d9f1f7bd7e569e9cf04062edaad69", 435968u},
	{"amdgpu/psp_14_0_3_ta.bin",
         "6ad94a3350a1f2cb04ed1bd962bcb233a64b6dc42a04a6e593167db1539bdda0", 287276u},
	{"amdgpu/psp_14_0_3_ta_kicker.bin",
         "b3dbe9a69dfb3df071856927f686c0c8329f338c7d445bb11535cb7509317093", 270624u},
	{"amdgpu/sdma_7_0_0.bin",
         "beaafb53993a106edd392392d5896245ae2a957c6d0f495d0002eec72ad8ad38", 47872u},
	{"amdgpu/sdma_7_0_1.bin",
         "73c29e1c1714ebc95d2221ba56e187910902891593010653bf9518937e414a59", 47104u},
	{"amdgpu/smu_14_0_2.bin",
         "1b2054e3f710d1ab8dbdf6ff35914ad376b51caa6337831260c955add874b2ee", 333236u},
	{"amdgpu/smu_14_0_3.bin",
         "7624724231b0986b59f59705e7c854c482193f6b3b591ebdda58cb62af81c010", 333236u},
	{"amdgpu/smu_14_0_3_kicker.bin",
         "c9b0cbef51cc2bfcf28238b904b3e9e089e3e43b226b2bae9d5fcd7be76253e5", 327424u},
	{"amdgpu/vcn_5_0_0.bin", "52180adaa4692d5c84e825b7e6ccc77ff925f87208b85ca49217dca9b65fe0a0",
         438288u},
	{"amdgpu/vcn_5_0_1.bin", "b9d53491d5d23a3391a677ff4ff4c7fa8d58b88087a96f990696def92ab48199",
         217680u},
	{"amdgpu/dcn_4_0_1_dmcub.bin",
         "c03367d86e6283b02d25bb3251e1dde8aa3e49d27a1abc7e2437694579e330e4", 368032u},
};

bool path_exists_dir(const std::string &p)
{
	struct stat st = {};
	return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

int mkdir_p(const std::string &dir)
{
	if (dir.empty())
		return -EINVAL;
	if (path_exists_dir(dir))
		return 0;
	std::string cur;
	size_t pos = 0u;
	if (dir[0] == '/') {
		cur = "/";
		pos = 1u;
	}
	while (pos <= dir.size()) {
		size_t next = dir.find('/', pos);
		std::string part =
			(next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
		if (!part.empty()) {
			if (!cur.empty() && cur.back() != '/')
				cur.push_back('/');
			cur += part;
			if (!path_exists_dir(cur)) {
				if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST)
					return -errno;
			}
		}
		if (next == std::string::npos)
			break;
		pos = next + 1u;
	}
	return 0;
}

bool ends_with_bin(const char *name)
{
	size_t len = std::strlen(name);
	return len > 4u && std::strcmp(name + len - 4u, ".bin") == 0;
}

int copy_regular_file_nofollow(const std::string &src, const std::string &dst, std::string *err)
{
	int in_fd = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (in_fd < 0) {
		int e = errno;
		if (err)
			*err = "open failed for " + src + ": " + std::strerror(e);
		return -e;
	}
	struct stat st = {};
	if (::fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		::close(in_fd);
		if (err)
			*err = "not a regular file: " + src;
		return -EINVAL;
	}
	int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (out_fd < 0) {
		int e = errno;
		::close(in_fd);
		if (err)
			*err = "create failed for " + dst + ": " + std::strerror(e);
		return -e;
	}
	std::vector<char> buf(1u << 16);
	int rc = 0;
	for (;;) {
		ssize_t n = ::read(in_fd, buf.data(), buf.size());
		if (n < 0) {
			if (errno == EINTR)
				continue;
			rc = -errno;
			if (err)
				*err = "read failed for " + src + ": " + std::strerror(-rc);
			break;
		}
		if (n == 0)
			break;
		size_t off = 0u;
		while (off < static_cast<size_t>(n)) {
			ssize_t w = ::write(out_fd, buf.data() + off, static_cast<size_t>(n) - off);
			if (w < 0) {
				if (errno == EINTR)
					continue;
				rc = -errno;
				if (err)
					*err = "write failed for " + dst + ": " +
					       std::strerror(-rc);
				break;
			}
			off += static_cast<size_t>(w);
		}
		if (rc != 0)
			break;
	}
	::close(in_fd);
	if (::close(out_fd) != 0 && rc == 0) {
		rc = -errno;
		if (err)
			*err = "close failed for " + dst + ": " + std::strerror(-rc);
	}
	if (rc != 0)
		(void)::unlink(dst.c_str());
	return rc;
}

int copy_amdgpu_bins_recursive(const std::string &src_dir, const std::string &dst_dir,
                               unsigned int depth, size_t *bin_count, std::string *err)
{
	if (depth > kFirmwareMaxDepth)
		return 0;
	DIR *dp = ::opendir(src_dir.c_str());
	if (!dp) {
		int e = errno;
		if (err)
			*err = "opendir failed for " + src_dir + ": " + std::strerror(e);
		return -e;
	}
	int rc = 0;
	while (struct dirent *ent = ::readdir(dp)) {
		const char *name = ent->d_name;
		if (name[0] == '.')
			continue;
		const std::string src_child = src_dir + "/" + name;
		const std::string dst_child = dst_dir + "/" + name;
		struct stat st = {};
		if (::lstat(src_child.c_str(), &st) != 0)
			continue;
		if (S_ISREG(st.st_mode)) {
			if (!ends_with_bin(name))
				continue;
			rc = copy_regular_file_nofollow(src_child, dst_child, err);
			if (rc != 0)
				break;
			if (bin_count)
				++(*bin_count);
		} else if (S_ISDIR(st.st_mode) && depth < kFirmwareMaxDepth) {
			if (::mkdir(dst_child.c_str(), 0755) != 0 && errno != EEXIST) {
				rc = -errno;
				if (err)
					*err = "mkdir failed for " + dst_child + ": " +
					       std::strerror(-rc);
				break;
			}
			rc = copy_amdgpu_bins_recursive(src_child, dst_child, depth + 1u, bin_count,
			                                err);
			if (rc != 0)
				break;
		}
	}
	::closedir(dp);
	return rc;
}

int write_file_atomic(const std::string &path, const std::string &content, std::string *err)
{
	const std::string tmp_path = path + ".tmp." + std::to_string(::getpid());
	int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		int e = errno;
		if (err)
			*err = "failed to create " + tmp_path + ": " + std::strerror(e);
		return -e;
	}
	size_t off = 0u;
	while (off < content.size()) {
		ssize_t w = ::write(fd, content.data() + off, content.size() - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			::close(fd);
			(void)::unlink(tmp_path.c_str());
			if (err)
				*err = "failed to write " + tmp_path + ": " + std::strerror(e);
			return -e;
		}
		off += static_cast<size_t>(w);
	}
	if (::close(fd) != 0) {
		int e = errno;
		(void)::unlink(tmp_path.c_str());
		if (err)
			*err = "failed to close " + tmp_path + ": " + std::strerror(e);
		return -e;
	}
	if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
		int e = errno;
		(void)::unlink(tmp_path.c_str());
		if (err)
			*err = "failed to rename " + tmp_path + " to " + path + ": " +
			       std::strerror(e);
		return -e;
	}
	return 0;
}

std::string read_small_text_file(const std::string &path)
{
	int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return {};
	std::string out;
	char buf[4096];
	for (;;) {
		ssize_t n = ::read(fd, buf, sizeof(buf));
		if (n > 0) {
			if (out.size() + static_cast<size_t>(n) > 65536u) {
				out.clear();
				break;
			}
			out.append(buf, static_cast<size_t>(n));
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	::close(fd);
	return out;
}

std::string user_firmware_root()
{
	const char *xdg = std::getenv("XDG_DATA_HOME");
	if (xdg && xdg[0] == '/')
		return strip_trailing_slashes(xdg) + "/macrdna/firmware";
	const char *home = std::getenv("HOME");
	if (home && home[0] == '/')
		return strip_trailing_slashes(home) + "/.local/share/macrdna/firmware";
	return {};
}

std::string find_git_executable()
{
	for (const char *cand : {"/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git"}) {
		if (::access(cand, X_OK) != 0)
			continue;
		std::string out;
		if (run_subprocess_capture({cand, "--version"}, &out) == 0)
			return cand;
	}
	return {};
}

std::string trim_ascii_ws(std::string s)
{
	size_t lo = 0u;
	while (lo < s.size() && (s[lo] == ' ' || s[lo] == '\t' || s[lo] == '\r' || s[lo] == '\n'))
		++lo;
	size_t hi = s.size();
	while (hi > lo && (s[hi - 1u] == ' ' || s[hi - 1u] == '\t' || s[hi - 1u] == '\r' ||
	                   s[hi - 1u] == '\n'))
		--hi;
	return s.substr(lo, hi - lo);
}

int install_firmware_all_runtime(std::string *err)
{
	auto fail = [&](const std::string &msg) {
		if (err)
			*err = msg;
		return 1;
	};

	const std::string fw_root = user_firmware_root();
	if (fw_root.empty())
		return fail("cannot determine user firmware directory (HOME and XDG_DATA_HOME are "
		            "unset or relative)");

	const std::string git_bin = find_git_executable();
	if (git_bin.empty())
		return fail("git is required to fetch firmware-all (install Xcode Command Line "
		            "Tools via "
		            "'xcode-select --install' or 'brew install git')");

	std::string repo_url = kFirmwareRepoUrl;
	if (const char *env = std::getenv("MACRDNA_FIRMWARE_REPO_URL"); env && env[0] != '\0') {
		if (env[0] == '-')
			return fail("invalid MACRDNA_FIRMWARE_REPO_URL (must not begin with '-')");
		repo_url = env;
	}

	ScopedTempDir tmp;
	if (!tmp.create("macrdna-firmware-all"))
		return fail("failed to create temporary directory: " +
		            std::string(std::strerror(errno)));
	const std::string clone_dir = tmp.path() + "/linux-firmware";

	std::printf("Fetching pinned linux-firmware %s (amdgpu/ sparse checkout)...\n",
	            kFirmwarePinnedTag);
	std::fflush(stdout);
	{
		std::string out;
		int rc = run_subprocess_capture({git_bin, "-c", "advice.detachedHead=false",
		                                 "clone", "--quiet", "--depth", "1",
		                                 "--filter=blob:none", "--sparse", "--branch",
		                                 kFirmwarePinnedTag, "--", repo_url, clone_dir},
		                                &out);
		if (rc != 0)
			return fail("git clone of linux-firmware failed (exit " +
			            std::to_string(rc) + ")" +
			            (out.empty() ? std::string{} : ": " + trim_ascii_ws(out)));
	}
	{
		std::string out;
		int rc = run_subprocess_capture({git_bin, "-C", clone_dir, "sparse-checkout", "set",
		                                 "--no-cone", "/amdgpu/",
		                                 "/LICENSES/LICENSE.amdgpu", "/WHENCE"},
		                                &out);
		if (rc != 0)
			return fail("git sparse-checkout failed (exit " + std::to_string(rc) + ")" +
			            (out.empty() ? std::string{} : ": " + trim_ascii_ws(out)));
	}

	std::printf("Verifying pinned commit (%s) and locked SHA-256 entries...\n",
	            kFirmwarePinnedCommit);
	std::fflush(stdout);
	{
		std::string head;
		int rc = run_subprocess_capture({git_bin, "-C", clone_dir, "rev-parse", "HEAD"},
		                                &head);
		head = trim_ascii_ws(head);
		if (rc != 0 || head != kFirmwarePinnedCommit)
			return fail("linux-firmware commit mismatch (got '" + head +
			            "', expected '" + kFirmwarePinnedCommit + "')");
	}

	std::string verify_err;
	if (verify_firmware_lock_entries(clone_dir, kFirmwareLockedEntries,
	                                 sizeof(kFirmwareLockedEntries) /
	                                         sizeof(kFirmwareLockedEntries[0]),
	                                 &verify_err) != 0) {
		return fail(verify_err);
	}

	size_t bin_count = 0u;
	std::string stage_err;
	if (stage_firmware_amdgpu_dir(clone_dir, fw_root, kFirmwarePinnedTag, kFirmwarePinnedCommit,
	                              &bin_count, &stage_err) != 0) {
		return fail(stage_err);
	}

	std::printf("Installed firmware-all (linux-firmware %s, %zu .bin files) at %s/amdgpu\n",
	            kFirmwarePinnedTag, bin_count, fw_root.c_str());
	std::printf("  Restart macrdnad ('macrdna service restart') if running so it loads the "
	            "expanded set.\n");
	return 0;
}

/* Display path for TinyGPU.app in messages (the default when the env override is invalid). */
std::string tinygpu_app_display_path()
{
	const std::string app = tinygpu_app_path();
	return app.empty() ? std::string("/Applications/TinyGPU.app") : app;
}

/*
 * Manifest-tracked runtimes are installed iff recorded; tinygpu is detected
 * from TinyGPU.app and firmware-all may also be installed in the user data dir.
 */
bool runtime_installed(const char *name, const RuntimeRecord *rec)
{
	if (std::strcmp(name, "tinygpu") == 0)
		return tinygpu_binary_present(tinygpu_app_path());
	if (std::strcmp(name, "firmware-all") == 0)
		return rec != nullptr || user_firmware_all_installed();
	return rec != nullptr;
}

void print_runtime_usage()
{
	std::printf(
		"Usage: macrdna runtime <command> [options]\n"
		"\n"
		"Commands:\n"
		"  list [--json]                             Show installed and available optional "
		"runtimes\n"
		"  install <name...> [--source PATH] [--no-deps] [--universal]\n"
		"                                            Build and stage optional runtime(s) "
		"into prefix\n"
		"                                            (--universal: radv only; universal "
		"arm64 + x86_64 build\n"
		"                                            for Rosetta 2, CrossOver, and Wine)\n"
		"  remove <name...>                          Remove installed optional runtime(s) "
		"from prefix\n"
		"\n"
		"Optional runtimes:\n");
	for (const auto &entry : known_optional_runtimes()) {
		std::printf("  %-14s %s\n", entry.name, entry.description);
	}
}

/*
 * Prefix that `runtime list|install|remove` operate on. An installed layout
 * manages itself; an in-tree build has no manifest of its own, so it manages
 * the prefix `install.sh` targets ($MACRDNA_HOME, else ~/.local/macrdna), which
 * is where `runtime install` stages files.
 */
InstallPaths runtime_target_paths(const InstallPaths &paths)
{
	if (paths.mode == LayoutMode::Installed)
		return paths;

	InstallPaths target = paths;
	if (const char *env = std::getenv("MACRDNA_HOME"); env && env[0] != '\0')
		target.root = strip_trailing_slashes(env);
	else if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
		target.root = std::string(home) + "/.local/macrdna";
	else
		target.root = "/tmp/macrdna";
	target.mode          = LayoutMode::Installed;
	target.bin_dir       = target.root + "/bin";
	target.libexec_dir   = target.root + "/libexec/macrdna";
	target.lib_dir       = target.root + "/lib";
	target.share_dir     = target.root + "/share/macrdna";
	target.manifest_path = target.share_dir + "/install.json";
	return target;
}

} /* namespace */

const std::vector<RuntimeCatalogEntry> &known_optional_runtimes()
{
	static const std::vector<RuntimeCatalogEntry> kCatalog = {
		{"tinygpu",
	         "Stock Apple-signed TinyGPU.app DriverKit host (pinned download, SHA-256 + "
	         "codesign verified)",
	         ""},
		{"hip",
	         "Native macOS HIP 7 runtime (libamdhip64.dylib, hrx-info, ROCm 7.0 sysroot)",
	         "cmake ninja llvm@22 lld@22"},
		{"radv",
	         "Mesa 26.2.4 RADV Vulkan ICD (libvulkan_radeon.dylib; --universal for Rosetta "
	         "2/CrossOver/Wine)",
	         "meson ninja pkg-config glslang"},
		{"hsa", "Native HSA runtime (libhsa-runtime64.dylib over zero-SIP macrdnad)", ""},
		{"firmware-all",
	         "Full pinned linux-firmware amdgpu/ microcode set for RDNA 3 & RDNA 4 GPUs", ""},
	};
	return kCatalog;
}

bool is_known_runtime(const std::string &name)
{
	for (const auto &entry : known_optional_runtimes()) {
		if (name == entry.name)
			return true;
	}
	return false;
}

std::string format_runtime_list_json(const InstallPaths &paths, const InstallManifest *manifest)
{
	JsonValue root = JsonValue::make_object();
	root["prefix"] = paths.root;
	root["mode"]   = (paths.mode == LayoutMode::Installed) ? "installed" : "in-tree";
	root["manifest_present"] = (manifest != nullptr);
	if (manifest && !manifest->source_root.empty())
		root["source_root"] = manifest->source_root;

	JsonValue arr = JsonValue::make_array();
	if (const RuntimeRecord *core = find_manifest_runtime(manifest, "core")) {
		JsonValue obj = JsonValue::make_object();
		obj["name"]        = "core";
		obj["installed"]   = true;
		obj["optional"]    = false;
		obj["version"]     = core->version;
		obj["file_count"]  = static_cast<int64_t>(core->files.size());
		obj["description"] = "Core macrdna daemon, DRM/KFD transport, Metal fabric, and CLI";
		obj["brew_deps"]   = "";
		arr.push_back(std::move(obj));
	}
	for (const auto &entry : known_optional_runtimes()) {
		const RuntimeRecord *rec = find_manifest_runtime(manifest, entry.name);
		bool installed = runtime_installed(entry.name, rec);
		std::string ver = rec ? rec->version : std::string{};
		size_t file_count = rec ? rec->files.size() : 0u;
		if (std::strcmp(entry.name, "firmware-all") == 0 && rec == nullptr && installed) {
			(void)user_firmware_all_installed(&ver, &file_count);
		}
		JsonValue obj = JsonValue::make_object();
		obj["name"]        = entry.name;
		obj["installed"] = installed;
		obj["optional"]    = true;
		obj["version"] = ver;
		obj["file_count"] = static_cast<int64_t>(file_count);
		obj["description"] = entry.description;
		obj["brew_deps"]   = entry.brew_deps;
		arr.push_back(std::move(obj));
	}
	root["runtimes"] = std::move(arr);
	return json_stringify(root) + "\n";
}

std::string format_runtime_list_text(const InstallPaths &paths, const InstallManifest *manifest)
{
	std::ostringstream oss;
	oss << "Prefix: " << paths.root
	    << " (" << ((paths.mode == LayoutMode::Installed) ? "installed" : "in-tree") << ")\n";
	if (manifest && !manifest->source_root.empty())
		oss << "Source: " << manifest->source_root << "\n";
	oss << "\n";

	auto append_row = [&](const char *name, bool installed, const std::string &version, const char *desc) {
		oss << "  " << name;
		size_t name_len = std::strlen(name);
		if (name_len < 14u)
			oss << std::string(14u - name_len, ' ');
		else
			oss << ' ';
		if (installed) {
			std::string st = "installed";
			if (!version.empty())
				st += " (" + version + ")";
			oss << st;
			if (st.size() < 22u)
				oss << std::string(22u - st.size(), ' ');
			else
				oss << ' ';
		} else {
			oss << "not installed         ";
		}
		oss << desc << "\n";
	};

	if (const RuntimeRecord *core = find_manifest_runtime(manifest, "core"))
		append_row("core", true, core->version, "Core macrdna daemon, DRM/KFD transport, Metal fabric, and CLI");
	for (const auto &entry : known_optional_runtimes()) {
		const RuntimeRecord *rec = find_manifest_runtime(manifest, entry.name);
		bool installed = runtime_installed(entry.name, rec);
		std::string ver = rec ? rec->version : std::string{};
		if (std::strcmp(entry.name, "firmware-all") == 0 && rec == nullptr && installed)
			(void)user_firmware_all_installed(&ver, nullptr);
		append_row(entry.name, installed, ver, entry.description);
	}
	return oss.str();
}

namespace {

/* 0 when `name` may be removed from a prefix; otherwise -errno with a user-facing message in *err. */
int check_removable_runtime(const std::string &name, std::string *err)
{
	if (name == "core") {
		if (err)
			*err = "cannot remove core runtime; remove the installation prefix directory directly instead";
		return -EINVAL;
	}
	if (name == "tinygpu") {
		if (err)
			*err = "tinygpu is a system DriverKit extension and is not removed automatically.\n"
			       "To uninstall it manually:\n"
			       "  1. Open System Settings > General > Login Items & Extensions > Driver Extensions\n"
			       "     and turn off / remove the TinyGPU extension.\n"
			       "  2. Quit TinyGPU and move the app bundle (" + tinygpu_app_display_path() +
			       ") to the Trash (may require sudo).";
		return -EPERM;
	}
	if (!is_known_runtime(name)) {
		if (err)
			*err = "unknown optional runtime: " + name;
		return -EINVAL;
	}
	return 0;
}

} /* namespace */

std::string user_firmware_dir()
{
	const std::string root = user_firmware_root();
	return root.empty() ? std::string{} : (root + "/amdgpu");
}

bool user_firmware_all_installed(std::string *version_out, size_t *file_count_out)
{
	const std::string root = user_firmware_root();
	if (root.empty())
		return false;
	const std::string amdgpu_dir = root + "/amdgpu";
	const std::string meta_path = root + "/firmware-all.json";
	if (!path_exists_dir(amdgpu_dir) || !path_exists_file(meta_path))
		return false;

	const std::string raw = read_small_text_file(meta_path);
	JsonValue doc;
	if (raw.empty() || json_parse(raw, doc) != 0 || !doc.is_object())
		return false;

	if (version_out) {
		if (const JsonValue *v = doc.find("version"); v && v->is_string())
			*version_out = v->as_string();
		else
			version_out->clear();
	}
	if (file_count_out) {
		if (const JsonValue *fc = doc.find("file_count");
		    fc && fc->is_number() && fc->as_int() >= 0)
			*file_count_out = static_cast<size_t>(fc->as_int());
		else
			*file_count_out = 0u;
	}
	return true;
}

int verify_firmware_lock_entries(const std::string &repo_root, const FirmwareLockEntry *entries,
                                 size_t entry_count, std::string *err)
{
	if (err)
		err->clear();
	if (repo_root.empty() || (!entries && entry_count > 0u)) {
		if (err)
			*err = "invalid firmware verification arguments";
		return -EINVAL;
	}
	for (size_t i = 0u; i < entry_count; ++i) {
		const FirmwareLockEntry &e = entries[i];
		if (!e.rel_path || !e.sha256 || !is_safe_relative_path(e.rel_path)) {
			if (err)
				*err = "invalid firmware lock entry path";
			return -EINVAL;
		}
		const std::string full = repo_root + "/" + e.rel_path;
		struct stat st = {};
		if (::lstat(full.c_str(), &st) != 0) {
			int code = errno;
			if (err)
				*err = std::string("missing locked firmware file '") + e.rel_path +
				       "'";
			return -code;
		}
		if (!S_ISREG(st.st_mode)) {
			if (err)
				*err = std::string(
					       "locked firmware entry is not a regular file: ") +
				       e.rel_path;
			return -EINVAL;
		}
		if (static_cast<uint64_t>(st.st_size) != e.size_bytes) {
			if (err)
				*err = std::string("size mismatch for '") + e.rel_path + "' (got " +
				       std::to_string(st.st_size) + ", expected " +
				       std::to_string(e.size_bytes) + ")";
			return -EINVAL;
		}
		const std::string got = sha256_file_hex(full);
		if (got.empty() || got != e.sha256) {
			if (err)
				*err = std::string("SHA-256 mismatch for '") + e.rel_path + "'";
			return -EINVAL;
		}
	}
	return 0;
}

int stage_firmware_amdgpu_dir(const std::string &src_repo_root, const std::string &dest_fw_root,
                              const std::string &version, const std::string &commit,
                              size_t *bin_count_out, std::string *err)
{
	if (err)
		err->clear();
	if (bin_count_out)
		*bin_count_out = 0u;
	if (src_repo_root.empty() || dest_fw_root.empty()) {
		if (err)
			*err = "firmware source or destination directory is empty";
		return -EINVAL;
	}

	const std::string src_amdgpu = src_repo_root + "/amdgpu";
	const std::string src_whence = src_repo_root + "/WHENCE";
	const std::string src_lic = src_repo_root + "/LICENSES/LICENSE.amdgpu";
	struct stat src_st = {};
	if (::lstat(src_amdgpu.c_str(), &src_st) != 0 || !S_ISDIR(src_st.st_mode)) {
		if (err)
			*err = "source repository missing real amdgpu/ directory";
		return -ENOENT;
	}
	if (!path_exists_file(src_whence) || !path_exists_file(src_lic)) {
		if (err)
			*err = "source repository missing WHENCE or LICENSES/LICENSE.amdgpu";
		return -ENOENT;
	}

	if (int rc = mkdir_p(dest_fw_root); rc != 0) {
		if (err)
			*err = "failed to create " + dest_fw_root + ": " + std::strerror(-rc);
		return rc;
	}

	std::string stage_tmpl = dest_fw_root + "/amdgpu.stage.XXXXXX";
	std::vector<char> stage_buf(stage_tmpl.begin(), stage_tmpl.end());
	stage_buf.push_back('\0');
	if (!::mkdtemp(stage_buf.data())) {
		int e = errno;
		if (err)
			*err = "mkdtemp failed under " + dest_fw_root + ": " + std::strerror(e);
		return -e;
	}
	const std::string stage_dir = stage_buf.data();
	auto cleanup_stage = [&]() {
		std::string ignored;
		(void)remove_dir_tree_nofollow(stage_dir, &ignored);
	};

	size_t bin_count = 0u;
	int rc = copy_amdgpu_bins_recursive(src_amdgpu, stage_dir, 0u, &bin_count, err);
	if (rc != 0) {
		cleanup_stage();
		return rc;
	}
	if (bin_count == 0u) {
		cleanup_stage();
		if (err)
			*err = "no .bin firmware files found under " + src_amdgpu;
		return -ENOENT;
	}
	rc = copy_regular_file_nofollow(src_whence, stage_dir + "/WHENCE", err);
	if (rc != 0) {
		cleanup_stage();
		return rc;
	}
	rc = copy_regular_file_nofollow(src_lic, stage_dir + "/LICENSE.amdgpu", err);
	if (rc != 0) {
		cleanup_stage();
		return rc;
	}
	(void)::chmod(stage_dir.c_str(), 0755);

	const std::string final_dir = dest_fw_root + "/amdgpu";
	const std::string backup_dir = dest_fw_root + "/amdgpu.old." + std::to_string(::getpid());
	bool moved_old = false;
	bool old_was_dir = false;
	struct stat fst = {};
	if (::lstat(final_dir.c_str(), &fst) == 0) {
		old_was_dir = S_ISDIR(fst.st_mode);
		struct stat bst = {};
		if (::lstat(backup_dir.c_str(), &bst) == 0) {
			if (S_ISDIR(bst.st_mode)) {
				std::string ignored;
				(void)remove_dir_tree_nofollow(backup_dir, &ignored);
			} else {
				(void)::unlink(backup_dir.c_str());
			}
		}
		if (::rename(final_dir.c_str(), backup_dir.c_str()) != 0) {
			int e = errno;
			cleanup_stage();
			if (err)
				*err = "failed to replace existing " + final_dir + ": " +
				       std::strerror(e);
			return -e;
		}
		moved_old = true;
	}
	if (::rename(stage_dir.c_str(), final_dir.c_str()) != 0) {
		int e = errno;
		if (moved_old)
			(void)::rename(backup_dir.c_str(), final_dir.c_str());
		cleanup_stage();
		if (err)
			*err = "failed to move staged firmware into " + final_dir + ": " +
			       std::strerror(e);
		return -e;
	}
	if (moved_old) {
		if (old_was_dir) {
			std::string ignored;
			(void)remove_dir_tree_nofollow(backup_dir, &ignored);
		} else {
			(void)::unlink(backup_dir.c_str());
		}
	}
	JsonValue meta = JsonValue::make_object();
	meta["version"] = version;
	meta["commit"] = commit;
	meta["file_count"] = static_cast<int64_t>(bin_count);
	rc = write_file_atomic(dest_fw_root + "/firmware-all.json", json_stringify(meta) + "\n",
	                       err);
	if (rc != 0)
		return rc;

	if (bin_count_out)
		*bin_count_out = bin_count;
	return 0;
}

int remove_user_firmware_all(std::string *err)
{
	if (err)
		err->clear();
	const std::string root = user_firmware_root();
	if (root.empty()) {
		if (err)
			*err = "cannot determine user firmware directory";
		return -EINVAL;
	}
	const std::string amdgpu_dir = root + "/amdgpu";
	const std::string meta_path = root + "/firmware-all.json";
	struct stat st_dir = {};
	struct stat st_meta = {};
	const bool has_dir = (::lstat(amdgpu_dir.c_str(), &st_dir) == 0);
	const bool has_meta = (::lstat(meta_path.c_str(), &st_meta) == 0);
	if (!has_dir && !has_meta) {
		if (err)
			*err = "runtime 'firmware-all' is not installed";
		return -ENOENT;
	}
	if (has_meta && ::unlink(meta_path.c_str()) != 0 && errno != ENOENT) {
		int e = errno;
		if (err)
			*err = "failed to unlink " + meta_path + ": " + std::strerror(e);
		return -e;
	}
	if (has_dir) {
		if (S_ISDIR(st_dir.st_mode)) {
			int rc = remove_dir_tree_nofollow(amdgpu_dir, err);
			if (rc != 0)
				return rc;
		} else if (::unlink(amdgpu_dir.c_str()) != 0 && errno != ENOENT) {
			int e = errno;
			if (err)
				*err = "failed to unlink " + amdgpu_dir + ": " + std::strerror(e);
			return -e;
		}
	}
	/* Prune empty macrdna/firmware and macrdna parent dirs without touching XDG_DATA_HOME / .local/share. */
	(void)::rmdir(root.c_str());
	const std::string macrdna_dir = parent_dir(root);
	if (!macrdna_dir.empty())
		(void)::rmdir(macrdna_dir.c_str());
	return 0;
}

int remove_runtime_from_prefix(const std::string &prefix,
			       const std::string &manifest_path,
			       const std::string &name,
			       std::string *err)
{
	if (err)
		err->clear();

	int vrc = check_removable_runtime(name, err);
	if (vrc != 0)
		return vrc;
	if (prefix.empty()) {
		if (err)
			*err = "install prefix path is empty";
		return -EINVAL;
	}

	InstallManifest manifest;
	std::string load_err;
	int rc = load_install_manifest(manifest_path, manifest, &load_err);
	if (rc != 0) {
		if (err)
			*err = load_err;
		return rc;
	}

	auto it = std::find_if(manifest.runtimes.begin(), manifest.runtimes.end(),
			       [&](const RuntimeRecord &r) { return r.name == name; });
	if (it == manifest.runtimes.end()) {
		if (err)
			*err = "runtime '" + name + "' is not installed in " + manifest_path;
		return -ENOENT;
	}

	/* Validate EVERY tracked file path before unlinking anything. */
	for (const auto &rel : it->files) {
		if (!is_safe_relative_path(rel)) {
			if (err)
				*err = "refusing unsafe manifest path for runtime '" + name + "': '" + rel + "'";
			return -EINVAL;
		}
	}

	char prefix_real_buf[PATH_MAX];
	std::string prefix_norm = strip_trailing_slashes(prefix);
	if (::realpath(prefix_norm.c_str(), prefix_real_buf) != nullptr)
		prefix_norm = strip_trailing_slashes(prefix_real_buf);

	/* Collect files still referenced by other installed runtimes so shared
	 * libraries (e.g., libmlg_drm.dylib shared by hip and radv) are preserved. */
	std::set<std::string> shared_files;
	for (auto other = manifest.runtimes.begin(); other != manifest.runtimes.end(); ++other) {
		if (other == it)
			continue;
		for (const auto &f : other->files)
			shared_files.insert(f);
	}

	/* Verify no intermediate symlink under prefix redirects a tracked entry outside prefix. */
	for (const auto &rel : it->files) {
		if (shared_files.count(rel) != 0u)
			continue;
		const std::string full = prefix_norm + "/" + rel;
		const std::string parent = parent_dir(full);
		char parent_real_buf[PATH_MAX];
		if (::realpath(parent.c_str(), parent_real_buf) != nullptr) {
			const std::string parent_real = strip_trailing_slashes(parent_real_buf);
			if (parent_real != prefix_norm &&
			    parent_real.rfind(prefix_norm + "/", 0u) != 0u) {
				if (err)
					*err = "refusing to remove path whose parent resolves outside prefix: " + rel;
				return -EPERM;
			}
		}
	}

	/* Remove tracked files/symlinks/directories strictly inside prefix. */
	for (const auto &rel : it->files) {
		if (shared_files.count(rel) != 0u)
			continue;
		const std::string full = prefix_norm + "/" + rel;
		struct stat st{};
		if (::lstat(full.c_str(), &st) != 0) {
			if (errno == ENOENT)
				continue;
			int e = errno;
			if (err)
				*err = "lstat failed for " + full + ": " + std::strerror(e);
			return -e;
		}
		if (S_ISDIR(st.st_mode)) {
			int rm_rc = remove_dir_tree_nofollow(full, err);
			if (rm_rc != 0)
				return rm_rc;
		} else {
			if (::unlink(full.c_str()) != 0 && errno != ENOENT) {
				int e = errno;
				if (err)
					*err = "failed to unlink " + full + ": " + std::strerror(e);
				return -e;
			}
		}
		prune_empty_parents(prefix_norm, full);
	}

	manifest.runtimes.erase(it);
	std::string save_err;
	rc = save_install_manifest(manifest_path, manifest, &save_err);
	if (rc != 0) {
		if (err)
			*err = save_err;
		return rc;
	}
	return 0;
}

int cmd_runtime(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_runtime_usage();
		return 0;
	}

	const std::string &sub = args[0];
	const InstallPaths target = runtime_target_paths(paths);

	if (sub == "list") {
		bool json_out = false;
		for (size_t i = 1u; i < args.size(); ++i) {
			if (args[i] == "--json") {
				json_out = true;
			} else if (args[i] == "-h" || args[i] == "--help") {
				std::printf("Usage: macrdna runtime list [--json]\n");
				return 0;
			} else {
				std::fprintf(stderr, "macrdna runtime list: unknown option '%s'\n", args[i].c_str());
				return 2;
			}
		}
		InstallManifest manifest;
		const bool has_manifest = (load_install_manifest(target.manifest_path, manifest) == 0);
		std::string out = json_out
					  ? format_runtime_list_json(target, has_manifest ? &manifest : nullptr)
					  : format_runtime_list_text(target, has_manifest ? &manifest : nullptr);
		std::fwrite(out.data(), 1u, out.size(), stdout);
		return 0;
	}

	if (sub == "install") {
		std::vector<std::string> names;
		std::string source_override;
		bool no_deps = false;
		bool universal = false;
		for (size_t i = 1u; i < args.size(); ++i) {
			const std::string &a = args[i];
			if (a == "-h" || a == "--help") {
				std::printf("Usage: macrdna runtime install <name...> [--source "
				            "PATH] [--no-deps] [--universal]\n"
				            "\n"
				            "  --universal   Build the radv runtime as universal "
				            "arm64 + x86_64 libraries so\n"
				            "                Rosetta 2, CrossOver, and Wine x86_64 "
				            "processes can load it\n");
				return 0;
			} else if (a == "--source") {
				if (i + 1u >= args.size()) {
					std::fprintf(stderr, "macrdna runtime install: --source requires a path\n");
					return 2;
				}
				source_override = args[++i];
			} else if (a == "--no-deps") {
				no_deps = true;
			} else if (a == "--universal") {
				universal = true;
			} else if (!a.empty() && a[0] == '-') {
				std::fprintf(stderr, "macrdna runtime install: unknown option '%s'\n", a.c_str());
				return 2;
			} else {
				if (!is_known_runtime(a)) {
					std::fprintf(stderr,
						     "macrdna runtime install: unknown runtime '%s'\n"
						     "Run 'macrdna runtime list' to see available optional runtimes.\n",
						     a.c_str());
					return 2;
				}
				names.push_back(a);
			}
		}
		if (names.empty()) {
			std::fprintf(stderr, "macrdna runtime install: specify at least one runtime name\n");
			return 2;
		}
		if (universal && std::find(names.begin(), names.end(), "radv") == names.end()) {
			std::fprintf(stderr, "macrdna runtime install: --universal only applies to "
			                     "the 'radv' runtime\n");
			return 2;
		}

		/*
		 * Self-contained runtimes (tinygpu, firmware-all) fetch pinned upstream
		 * artifacts directly and do not require a local macrdna source checkout.
		 */
		if (std::find(names.begin(), names.end(), "tinygpu") != names.end()) {
			std::string err;
			if (install_tinygpu_runtime(&err) != 0) {
				std::fprintf(stderr, "macrdna runtime install: tinygpu: %s\n", err.c_str());
				return 1;
			}
			names.erase(std::remove(names.begin(), names.end(), std::string("tinygpu")), names.end());
			if (names.empty())
				return 0;
		}
		if (std::find(names.begin(), names.end(), "firmware-all") != names.end()) {
			std::string err;
			if (install_firmware_all_runtime(&err) != 0) {
				std::fprintf(stderr, "macrdna runtime install: firmware-all: %s\n",
				             err.c_str());
				return 1;
			}
			names.erase(std::remove(names.begin(), names.end(),
			                        std::string("firmware-all")),
			            names.end());
			if (names.empty())
				return 0;
		}
		InstallManifest manifest;
		const bool has_manifest = (load_install_manifest(target.manifest_path, manifest) == 0);

		std::string source_root = source_override;
		if (source_root.empty() && has_manifest && !manifest.source_root.empty())
			source_root = manifest.source_root;
		if (source_root.empty() && paths.mode == LayoutMode::InTree)
			source_root = paths.root;

		const std::string script = source_root.empty() ? std::string{} : (source_root + "/scripts/install-prefix.sh");
		if (script.empty() || !path_exists_file(script)) {
			std::fprintf(stderr,
				     "macrdna runtime install: macrdna source tree not found (checked '%s').\n",
				     script.empty() ? "<unset>" : script.c_str());
			if (paths.mode == LayoutMode::Installed) {
				std::fprintf(stderr,
					     "This packaged/Homebrew install does not ship the source tree used to build runtimes\n"
					     "and install.json records no usable source_root. Install a release that bundles the\n"
					     "runtime, or point at a checkout with:\n");
			} else {
				std::fprintf(stderr, "Re-run with:\n");
			}
			std::fprintf(stderr, "  macrdna runtime install <name> --source /path/to/macrdna\n");
			return 1;
		}

		const std::string &target_prefix = target.root;

		std::string csv;
		for (size_t i = 0u; i < names.size(); ++i) {
			if (i > 0u)
				csv.push_back(',');
			csv += names[i];
		}

		std::vector<std::string> cmd = {
			"/bin/bash", script,
			"--prefix", target_prefix,
			"--only-extra", csv,
			"--no-symlink",
		};
		if (no_deps)
			cmd.push_back("--no-deps");
		if (universal)
			cmd.push_back("--radv-universal");

		int rc = run_subprocess_inherit(cmd);
		if (rc == 0 && target.mode == LayoutMode::Installed) {
			for (const auto &n : names) {
				if (is_discovery_runtime(n)) {
					(void)refresh_sdk_registration_if_present(
						target, make_default_sdk_registration_env());
					break;
				}
			}
		}
		return rc < 0 ? 1 : rc;
	}

	if (sub == "remove") {
		std::vector<std::string> names;
		for (size_t i = 1u; i < args.size(); ++i) {
			const std::string &a = args[i];
			if (a == "-h" || a == "--help") {
				std::printf("Usage: macrdna runtime remove <name...>\n");
				return 0;
			} else if (!a.empty() && a[0] == '-') {
				std::fprintf(stderr, "macrdna runtime remove: unknown option '%s'\n", a.c_str());
				return 2;
			} else {
				names.push_back(a);
			}
		}
		if (names.empty()) {
			std::fprintf(stderr, "macrdna runtime remove: specify at least one runtime name\n");
			return 2;
		}

		/* Validate every name before removing anything so a mixed invocation is all-or-nothing. */
		for (const auto &name : names) {
			std::string err;
			int rc = check_removable_runtime(name, &err);
			if (rc != 0) {
				std::fprintf(stderr, "macrdna runtime remove: %s\n", err.c_str());
				return 1;
			}
		}

		for (const auto &name : names) {
			if (name == "firmware-all") {
				std::string uerr;
				const std::string udir = user_firmware_dir();
				int urc = remove_user_firmware_all(&uerr);
				InstallManifest m;
				const bool in_manifest =
					(load_install_manifest(target.manifest_path, m) == 0 &&
				         find_manifest_runtime(&m, "firmware-all") != nullptr);
				if (urc == 0)
					std::printf("Removed runtime 'firmware-all' from %s\n",
					            udir.c_str());
				if (in_manifest) {
					std::string perr;
					int prc = remove_runtime_from_prefix(
						target.root, target.manifest_path, name, &perr);
					if (prc != 0) {
						std::fprintf(stderr, "macrdna runtime remove: %s\n",
						             perr.c_str());
						return 1;
					}
					std::printf("Removed runtime 'firmware-all' from %s\n",
					            target.root.c_str());
				} else if (urc != 0) {
					std::fprintf(stderr, "macrdna runtime remove: %s\n",
					             uerr.c_str());
					return 1;
				}
				continue;
			}
			std::string err;
			int rc = remove_runtime_from_prefix(target.root, target.manifest_path, name, &err);
			if (rc != 0) {
				std::fprintf(stderr, "macrdna runtime remove: %s\n", err.c_str());
				return 1;
			}
			std::printf("Removed runtime '%s' from %s\n", name.c_str(), target.root.c_str());
		}
		if (target.mode == LayoutMode::Installed) {
			for (const auto &n : names) {
				if (is_discovery_runtime(n)) {
					(void)refresh_sdk_registration_if_present(
						target, make_default_sdk_registration_env());
					break;
				}
			}
		}
		return 0;
	}

	std::fprintf(stderr, "macrdna runtime: unknown subcommand '%s'\nRun 'macrdna runtime --help' for usage.\n",
		     sub.c_str());
	return 2;
}

} /* namespace macrdna::cli */

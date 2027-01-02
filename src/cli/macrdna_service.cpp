/*
 * macrdna CLI: src/cli/macrdna_service.cpp
 */

#include "cli/macrdna_service.h"
#include "cli/macrdna_daemon_check.h"
#include "cli/macrdna_doctor.h"
#include "cli/json.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace macrdna::cli {
namespace {

constexpr const char *kLabelmacrdnad   = "com.macrdna.macrdnad";
constexpr const char *kLabelServe     = "com.macrdna.llama-server";
constexpr const char *kLabelLoomServe = "com.macrdna.loom-serve";
constexpr const char *kLabelDockAgent = "com.macrdna.dock-agent";
constexpr const char *kLabelDisplayAgent = "com.macrdna.display-agent";

constexpr const char *kSystemLaunchPath =
	"/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";

constexpr const char *kWaitAndExecScript =
	"macrdna=\"$1\"; sock=\"$2\"; label=\"$3\"; shift 3; "
	"i=0; "
	"while [ \"$i\" -lt 120 ]; do "
	"\"$macrdna\" status --socket \"$sock\" >/dev/null 2>&1 && break; "
	"i=$((i + 1)); sleep 0.5; "
	"done; "
	"\"$macrdna\" status --socket \"$sock\" >/dev/null 2>&1 || "
	"{ echo \"$label: timed out waiting for macrdnad on $sock\" >&2; exit 1; }; "
	"exec \"$@\"";

struct PlistSpec {
	std::string                                     label;
	std::vector<std::string>                        program_args;
	std::vector<std::pair<std::string, std::string>> env_vars;
	std::string                                     working_dir;
	std::string                                     process_type = "Interactive";
	uint32_t                                        exit_timeout = 30u;
	std::string                                     log_path;
	std::string                                     launch_path;
};

/*
 * LaunchAgent PATH: a custom Homebrew prefix and the macrdna bin dir come
 * ahead of the stock locations so the agent resolves the same tools as the CLI.
 */
std::string launch_agent_path(const InstallPaths &paths)
{
	std::string out;
	auto add = [&out](const std::string &dir) {
		if (dir.empty())
			return;
		const std::string padded_out = ":" + out + ":";
		if (padded_out.find(":" + dir + ":") != std::string::npos)
			return;
		if (!out.empty())
			out += ':';
		out += dir;
	};
	if (const char *hb = std::getenv("HOMEBREW_PREFIX"); hb && hb[0] != '\0') {
		std::string prefix = hb;
		while (prefix.size() > 1u && prefix.back() == '/')
			prefix.pop_back();
		add(prefix + "/bin");
	}
	add("/opt/homebrew/bin");
	add("/usr/local/bin");
	add(paths.bin_dir);
	add("/usr/bin");
	add("/bin");
	add("/usr/sbin");
	add("/sbin");
	return out;
}

std::string render_plist_xml(const PlistSpec &spec)
{
	std::ostringstream oss;
	oss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	       "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    << "<plist version=\"1.0\">\n"
	    << "<dict>\n"
	    << "\t<key>Label</key>\n"
	    << "\t<string>" << xml_escape(spec.label) << "</string>\n"
	    << "\t<key>ProgramArguments</key>\n"
	    << "\t<array>\n";
	for (const auto &arg : spec.program_args)
		oss << "\t\t<string>" << xml_escape(arg) << "</string>\n";
	oss << "\t</array>\n"
	    << "\t<key>EnvironmentVariables</key>\n"
	    << "\t<dict>\n"
	    << "\t\t<key>PATH</key>\n"
	    << "\t\t<string>" << xml_escape(spec.launch_path.empty() ? kSystemLaunchPath : spec.launch_path)
	    << "</string>\n";
	for (const auto &kv : spec.env_vars) {
		oss << "\t\t<key>" << xml_escape(kv.first) << "</key>\n"
		    << "\t\t<string>" << xml_escape(kv.second) << "</string>\n";
	}
	oss << "\t</dict>\n";
	if (!spec.working_dir.empty()) {
		oss << "\t<key>WorkingDirectory</key>\n"
		    << "\t<string>" << xml_escape(spec.working_dir) << "</string>\n";
	}
	oss << "\t<key>RunAtLoad</key>\n"
	    << "\t<true/>\n"
	    << "\t<key>KeepAlive</key>\n"
	    << "\t<true/>\n"
	    << "\t<key>ThrottleInterval</key>\n"
	    << "\t<integer>10</integer>\n"
	    << "\t<key>ExitTimeOut</key>\n"
	    << "\t<integer>" << spec.exit_timeout << "</integer>\n"
	    << "\t<key>ProcessType</key>\n"
	    << "\t<string>" << xml_escape(spec.process_type) << "</string>\n"
	    << "\t<key>StandardOutPath</key>\n"
	    << "\t<string>" << xml_escape(spec.log_path) << "</string>\n"
	    << "\t<key>StandardErrorPath</key>\n"
	    << "\t<string>" << xml_escape(spec.log_path) << "</string>\n"
	    << "</dict>\n"
	    << "</plist>\n";
	return oss.str();
}

/*
 * Control characters a plist value may not hold: the C0 controls XML 1.0 forbids (all but TAB,
 * LF, and CR), plus DEL, which XML 1.0 allows but macrdna rejects as a control character.
 */
bool is_control_byte(unsigned char c)
{
	return (c < 0x20u && c != '\t' && c != '\n' && c != '\r') || c == 0x7fu;
}

std::string plist_unsafe_error(std::string_view what)
{
	return std::string(what) + " contains control characters, characters XML 1.0 forbids, or "
	                           "invalid UTF-8 that a LaunchAgent plist cannot hold";
}

/* True when every named value can be carried by a plist; otherwise err names the first one. */
bool plist_values_safe(
	std::initializer_list<std::pair<std::string_view, std::string_view>> named_values,
	std::string &err)
{
	for (const auto &[what, value] : named_values) {
		if (!is_plist_safe_text(value)) {
			err = plist_unsafe_error(what);
			return false;
		}
	}
	return true;
}

/*
 * Render spec into out only when every value it embeds can be carried by a plist. Renderers name
 * their options first; this names what remains (install prefix, PATH, log path, inherited
 * environment, discovered binary paths) and never drops or rewrites bytes.
 */
int render_checked_plist(const PlistSpec &spec, std::string &out, std::string &err)
{
	if (!plist_values_safe(
		    {{"the install prefix", spec.working_dir},
	             {"PATH (from HOMEBREW_PREFIX or the install prefix)", spec.launch_path},
	             {"the log directory", spec.log_path}},
		    err))
		return -EINVAL;
	for (const auto &[name, value] : spec.env_vars) {
		if (!is_plist_safe_text(value)) {
			err = plist_unsafe_error("environment variable " + name);
			return -EINVAL;
		}
	}
	for (const auto &arg : spec.program_args) {
		if (!is_plist_safe_text(arg)) {
			err = plist_unsafe_error("a program path or argument");
			return -EINVAL;
		}
	}
	out = render_plist_xml(spec);
	return 0;
}

std::string macrdna_cli_binary_path(const InstallPaths &paths)
{
	if (!paths.bin_dir.empty())
		return paths.bin_dir + "/macrdna";
	if (!paths.exe_path.empty())
		return paths.exe_path;
	return "macrdna";
}

/* True when `bin -c 'import sys'` exits 0 (rejects dangling shims and unlicensed stubs). */
bool python3_runs(const std::string &bin)
{
	const pid_t pid = ::fork();
	if (pid < 0)
		return false;
	if (pid == 0) {
		const int devnull = ::open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			::dup2(devnull, STDIN_FILENO);
			::dup2(devnull, STDOUT_FILENO);
			::dup2(devnull, STDERR_FILENO);
			::close(devnull);
		}
		::execl(bin.c_str(), bin.c_str(), "-c", "import sys", static_cast<char *>(nullptr));
		_exit(127);
	}
	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return false;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/*
 * python3 for the dock agent: $MACRDNA_PYTHON, then Homebrew, then PATH, then
 * /usr/bin. Returns the first candidate that executes, else the first
 * executable one, else /usr/bin/python3.
 */
std::string find_python3_bin()
{
	std::vector<std::string> cands;
	if (const char *env = std::getenv("MACRDNA_PYTHON"); env && env[0] != '\0')
		cands.emplace_back(env);
	if (const char *hb = std::getenv("HOMEBREW_PREFIX"); hb && hb[0] != '\0') {
		std::string prefix = hb;
		while (prefix.size() > 1u && prefix.back() == '/')
			prefix.pop_back();
		cands.push_back(prefix + "/bin/python3");
	}
	cands.emplace_back("/opt/homebrew/bin/python3");
	cands.emplace_back("/usr/local/bin/python3");
	if (const char *path = std::getenv("PATH"); path && path[0] != '\0') {
		const std::string all = path;
		size_t pos = 0u;
		while (pos <= all.size()) {
			size_t end = all.find(':', pos);
			if (end == std::string::npos)
				end = all.size();
			if (end > pos && all[pos] == '/')
				cands.push_back(all.substr(pos, end - pos) + "/python3");
			pos = end + 1u;
		}
	}
	cands.emplace_back("/usr/bin/python3");

	std::string first_exec;
	for (const auto &cand : cands) {
		if (::access(cand.c_str(), X_OK) != 0)
			continue;
		if (first_exec.empty())
			first_exec = cand;
		if (python3_runs(cand))
			return cand;
	}
	return first_exec.empty() ? std::string("/usr/bin/python3") : first_exec;
}

std::string format_host_port(const std::string &host, uint16_t port)
{
	if (host.find(':') != std::string::npos && (host.empty() || host.front() != '['))
		return "[" + host + "]:" + std::to_string(port);
	return host + ":" + std::to_string(port);
}

std::string listen_to_client_url(const std::string &host, uint16_t port)
{
	std::string client_host = host;
	if (client_host.empty() || client_host == "0.0.0.0" || client_host == "::" || client_host == "[::]")
		client_host = "127.0.0.1";
	return "http://" + format_host_port(client_host, port);
}

bool parse_u32_range(const std::string &s, uint32_t lo, uint32_t hi, uint32_t &out)
{
	if (s.empty() || s[0] == '-' || s[0] == '+')
		return false;
	char *end = nullptr;
	errno = 0;
	unsigned long v = std::strtoul(s.c_str(), &end, 10);
	if (errno != 0 || end == nullptr || *end != '\0')
		return false;
	if (v < lo || v > hi)
		return false;
	out = static_cast<uint32_t>(v);
	return true;
}

bool parse_listen_addr(const std::string &addr, std::string &host_out, uint16_t &port_out)
{
	if (addr.empty())
		return false;
	std::string host;
	std::string port_str;
	if (addr.front() == '[') {
		size_t rb = addr.find(']');
		if (rb == std::string::npos || rb + 2u > addr.size() || addr[rb + 1u] != ':')
			return false;
		host = addr.substr(0u, rb + 1u);
		port_str = addr.substr(rb + 2u);
	} else {
		size_t colon = addr.rfind(':');
		if (colon == std::string::npos)
			return false;
		host = addr.substr(0u, colon);
		port_str = addr.substr(colon + 1u);
		if (host.empty())
			host = "0.0.0.0";
	}
	uint32_t p = 0u;
	if (!parse_u32_range(port_str, 1u, 65535u, p))
		return false;
	host_out = host;
	port_out = static_cast<uint16_t>(p);
	return true;
}

bool file_exists(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool path_exists(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::stat(path.c_str(), &st) == 0;
}

bool dir_exists(const std::string &path)
{
	struct stat st{};
	return !path.empty() && ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

int mkdir_p(const std::string &dir)
{
	if (dir.empty())
		return -EINVAL;
	if (dir_exists(dir))
		return 0;
	std::string cur;
	size_t pos = 0u;
	if (dir[0] == '/') {
		cur = "/";
		pos = 1u;
	}
	while (pos <= dir.size()) {
		size_t next = dir.find('/', pos);
		std::string part = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
		if (!part.empty()) {
			if (!cur.empty() && cur.back() != '/')
				cur.push_back('/');
			cur += part;
			if (!dir_exists(cur)) {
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

std::string home_dir()
{
	if (const char *h = std::getenv("HOME"); h && h[0] != '\0')
		return std::string(h);
	return "/tmp";
}

std::string default_agents_dir()
{
	return home_dir() + "/Library/LaunchAgents";
}

std::string default_logs_dir()
{
	return home_dir() + "/Library/Logs/macrdna";
}

std::string plist_path_for(const std::string &agents_dir, const char *label)
{
	return agents_dir + "/" + label + ".plist";
}

int run_cmd_capture(const std::vector<std::string> &argv, std::string &out)
{
	out.clear();
	if (argv.empty())
		return -EINVAL;
	int pipefd[2] = {-1, -1};
	if (::pipe(pipefd) != 0)
		return -errno;

	pid_t pid = ::fork();
	if (pid < 0) {
		int e = errno;
		::close(pipefd[0]);
		::close(pipefd[1]);
		return -e;
	}
	if (pid == 0) {
		::close(pipefd[0]);
		::dup2(pipefd[1], STDOUT_FILENO);
		::dup2(pipefd[1], STDERR_FILENO);
		::close(pipefd[1]);
		int devnull = ::open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			::dup2(devnull, STDIN_FILENO);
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

	::close(pipefd[1]);
	char buf[4096];
	while (true) {
		ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
		if (n > 0) {
			out.append(buf, static_cast<size_t>(n));
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	::close(pipefd[0]);

	int status = 0;
	while (::waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 128;
}

std::string gui_domain()
{
	return "gui/" + std::to_string(static_cast<unsigned long>(::getuid()));
}

void bootout_label(const std::string &agents_dir, const char *label)
{
	const std::string dom = gui_domain();
	const std::string svc = dom + "/" + label;
	const std::string plist = plist_path_for(agents_dir, label);
	std::string ignored;
	run_cmd_capture({"/bin/launchctl", "bootout", svc}, ignored);
	if (file_exists(plist))
		run_cmd_capture({"/bin/launchctl", "bootout", dom, plist}, ignored);

	for (int i = 0; i < 60; ++i) {
		if (run_cmd_capture({"/bin/launchctl", "print", svc}, ignored) != 0)
			return;
		::usleep(500000);
	}
	std::fprintf(stderr, "macrdna service: warning: %s still loaded after 30s\n", label);
}

void remove_label(const std::string &agents_dir, const char *label)
{
	bootout_label(agents_dir, label);
	const std::string plist = plist_path_for(agents_dir, label);
	if (file_exists(plist))
		::unlink(plist.c_str());
}

int bootstrap_label(const std::string &agents_dir, const char *label)
{
	const std::string plist = plist_path_for(agents_dir, label);
	if (!file_exists(plist))
		return 0;
	bootout_label(agents_dir, label);
	std::string out;
	int rc = run_cmd_capture({"/bin/launchctl", "bootstrap", gui_domain(), plist}, out);
	if (rc != 0) {
		std::fprintf(stderr, "macrdna service: launchctl bootstrap %s failed (rc=%d): %s\n",
			     label, rc, out.c_str());
		return rc;
	}
	return 0;
}

std::string read_tail_file(const std::string &path, size_t max_bytes)
{
	int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return {};
	struct stat st = {};
	if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
		::close(fd);
		return {};
	}
	off_t off = 0;
	if (static_cast<uint64_t>(st.st_size) > max_bytes)
		off = st.st_size - static_cast<off_t>(max_bytes);
	if (off > 0 && ::lseek(fd, off, SEEK_SET) < 0) {
		::close(fd);
		return {};
	}
	std::string out;
	char buf[4096];
	while (out.size() < max_bytes) {
		size_t want = std::min<size_t>(sizeof(buf), max_bytes - out.size());
		ssize_t n = ::read(fd, buf, want);
		if (n > 0) {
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

std::string sanitize_single_line(std::string_view raw)
{
	std::string s;
	s.reserve(raw.size());
	for (unsigned char c : raw) {
		if (c >= 0x20u && c < 0x7fu)
			s.push_back(static_cast<char>(c));
		else if (c == '\t')
			s.push_back(' ');
	}
	size_t lo = 0u;
	while (lo < s.size() && s[lo] == ' ')
		++lo;
	size_t hi = s.size();
	while (hi > lo && s[hi - 1u] == ' ')
		--hi;
	s = s.substr(lo, hi - lo);
	constexpr size_t kMaxHintLen = 200u;
	if (s.size() > kMaxHintLen) {
		s.resize(kMaxHintLen - 3u);
		s += "...";
	}
	return s;
}

bool is_daemon_banner_line(std::string_view line)
{
	return line.rfind("=== macrdnad", 0u) == 0u || line.rfind("[macrdnad] version ", 0u) == 0u;
}

bool detect_amd_pcie_gpu_live()
{
	std::string pci_out;
	if (run_cmd_capture({"/usr/sbin/ioreg", "-r", "-c", "IOPCIDevice", "-l"}, pci_out) != 0)
		return false;
	std::string dev_hex;
	return find_amd_pci_device(pci_out, dev_hex);
}

int write_text_file(const std::string &path, const std::string &content)
{
	static std::atomic<uint64_t> g_tmp_seq{0};
	std::string tmp;
	int fd = -1;
	for (int attempt = 0; attempt < 16; ++attempt) {
		const uint64_t seq = g_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
		tmp = path + ".tmp." + std::to_string(static_cast<unsigned long>(::getpid())) +
		      "." + std::to_string(seq);
		fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		            0644);
		if (fd >= 0)
			break;
		if (errno != EEXIST)
			return -errno;
	}
	if (fd < 0)
		return -EEXIST;

	size_t off = 0u;
	while (off < content.size()) {
		ssize_t n = ::write(fd, content.data() + off, content.size() - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			::close(fd);
			::unlink(tmp.c_str());
			return -e;
		}
		off += static_cast<size_t>(n);
	}
	if (::close(fd) != 0) {
		int e = errno;
		::unlink(tmp.c_str());
		return -e;
	}
	if (::rename(tmp.c_str(), path.c_str()) != 0) {
		int e = errno;
		::unlink(tmp.c_str());
		return -e;
	}
	return 0;
}

std::string extract_launchctl_field(const std::string &text, const std::string &key)
{
	const std::string needle = key + " = ";
	size_t pos = text.find(needle);
	if (pos == std::string::npos)
		return {};
	pos += needle.size();
	size_t end = text.find_first_of("\r\n", pos);
	std::string val = (end == std::string::npos) ? text.substr(pos) : text.substr(pos, end - pos);
	while (!val.empty() && (val.back() == ' ' || val.back() == '\t'))
		val.pop_back();
	return val;
}
std::string query_macrdnad_service_state(const std::string &agents_dir)
{
	std::string out;
	if (run_cmd_capture({"/bin/launchctl", "print", gui_domain() + "/" + kLabelmacrdnad},
	                    out) == 0) {
		std::string state = extract_launchctl_field(out, "state");
		return state.empty() ? std::string("unknown") : state;
	}
	if (file_exists(plist_path_for(agents_dir, kLabelmacrdnad)))
		return "installed (stopped)";
	return "not installed";
}

void print_service_usage()
{
	std::printf(
		"Usage: macrdna service <command> [options]\n"
		"\n"
		"Commands:\n"
		"  install    Write LaunchAgent plists and bootstrap services\n"
		"  status     Show launchd service state and macrdnad GPU status\n"
		"  logs       Show or tail LaunchAgent logs under ~/Library/Logs/macrdna\n"
		"  restart    Restart installed macrdna LaunchAgents\n"
		"  start      Start installed macrdna LaunchAgents\n"
		"  stop       Stop installed macrdna LaunchAgents\n"
		"  uninstall  Bootout and remove all macrdna LaunchAgent plists\n"
		"\n"
		"Install options:\n"
		"  --socket PATH              macrdnad Unix socket (default: /tmp/macrdnad.sock)\n"
		"  --gaming                   Run macrdnad with its gaming DART preset (explicit "
		"slab flags override it)\n"
		"  --display                  Enable the macrdnad display engine (direct scanout)\n"
		"  --desktop                  Mirror the macOS desktop to the eGPU display "
		"(implies --display;\n"
		"                             installs com.macrdna.display-agent)\n"
		"  --desktop-connector NAME   Connector for the desktop mirror (default: auto)\n"
		"  --desktop-poll-ms MS       Display-agent hotplug poll interval, 50-5000 "
		"(default: 250)\n"
		"  --no-gaming | --no-display | --no-desktop\n"
		"                             Turn the matching option off (default)\n"
		"  --slabs N                  Initial DART slabs (default: 8; gaming preset when "
		"--gaming)\n"
		"  --max-slabs M              Max dynamic DART slabs (default: 16; gaming preset "
		"when --gaming)\n"
		"  --slab-mib S               Slab size in MiB (default: 64; gaming preset when "
		"--gaming)\n"
		"  --power-limit W            GPU power limit in watts for macrdnad (1-2000)\n"
		"  --no-overdrive             Do not enable GPU overdrive in macrdnad\n"
		"  --server KIND              Model server: macrdna-serve | loom-serve | none\n"
		"  --no-server                Install macrdnad without a model server\n"
		"  --model PATH               Model file/dir for macrdna-serve or loom-serve\n"
		"  --mode MODE                Engine mode for macrdna-serve (e.g. layer-split)\n"
		"  --host ADDR                Listen host for macrdna-serve (default: 127.0.0.1)\n"
		"  --port PORT                Listen port (default: 18080)\n"
		"  --preset NAME              loom-serve preset (default: chat-r9700)\n"
		"  --listen HOST:PORT         Listen host:port for loom-serve\n"
		"  --dock-host URL            Enable com.macrdna.dock-agent for Negent Dockr URL\n"
		"  --dock-fallback-host URL   Fallback Negent Dockr URL\n"
		"  --dock-volume PATH         Specific /Volumes/<name> mount to report\n"
		"  --dock-interval SEC        Dock telemetry interval in seconds (default: 2)\n"
		"  --no-dock                  Do not install com.macrdna.dock-agent\n"
		"  -- [args...]               Extra flags forwarded to the model server\n");
}

void print_logs_usage()
{
	std::printf("Usage: macrdna logs [macrdnad|serve|loom-serve|dock-agent|display-agent|all] "
	            "[-n N] [-f|--follow]\n");
}

} /* namespace */

std::string xml_escape(std::string_view s)
{
	std::string out;
	out.reserve(s.size());
	for (char c : s) {
		switch (c) {
		case '&':  out += "&amp;";  break;
		case '<':  out += "&lt;";   break;
		case '>':  out += "&gt;";   break;
		case '"':  out += "&quot;"; break;
		case '\'': out += "&apos;"; break;
		default:   out.push_back(c); break;
		}
	}
	return out;
}

bool is_plist_safe_text(std::string_view s)
{
	for (char c : s) {
		if (is_control_byte(static_cast<unsigned char>(c)))
			return false;
	}
	/*
	 * XML 1.0 excludes the noncharacters U+FFFE and U+FFFF. Their encodings cannot
	 * straddle code point boundaries in valid UTF-8, so a byte search is exact.
	 */
	return is_valid_utf8(s) && s.find("\xef\xbf\xbe") == std::string_view::npos &&
	       s.find("\xef\xbf\xbf") == std::string_view::npos;
}

bool path_is_external_volume(std::string_view path)
{
	return path == "/Volumes" || path.rfind("/Volumes/", 0u) == 0u;
}

int parse_service_install_args(const std::vector<std::string> &args,
			       ServiceInstallConfig &cfg,
			       std::string &err)
{
	err.clear();
	bool server_explicit = false;
	bool no_display_explicit = false;
	for (size_t i = 0u; i < args.size(); ++i) {
		const std::string &a = args[i];
		auto need_val = [&](const char *flag, std::string &dst) -> bool {
			if (i + 1u >= args.size()) {
				err = std::string(flag) + " requires a value";
				return false;
			}
			dst = args[++i];
			return true;
		};

		if (a == "--") {
			for (size_t j = i + 1u; j < args.size(); ++j)
				cfg.extra_server_args.push_back(args[j]);
			break;
		} else if (a == "--socket") {
			if (!need_val("--socket", cfg.socket_path)) return -EINVAL;
		} else if (a == "--slabs") {
			std::string v;
			if (!need_val("--slabs", v)) return -EINVAL;
			if (!parse_u32_range(v, 1u, 64u, cfg.slabs)) {
				err = "invalid --slabs value: " + v;
				return -EINVAL;
			}
			cfg.slabs_explicit = true;
		} else if (a == "--max-slabs") {
			std::string v;
			if (!need_val("--max-slabs", v)) return -EINVAL;
			if (!parse_u32_range(v, 1u, 64u, cfg.max_slabs)) {
				err = "invalid --max-slabs value: " + v;
				return -EINVAL;
			}
			cfg.max_slabs_explicit = true;
		} else if (a == "--power-limit") {
			std::string v;
			if (!need_val("--power-limit", v)) return -EINVAL;
			if (!parse_u32_range(v, 1u, 2000u, cfg.power_limit_w)) {
				err = "invalid --power-limit value: " + v;
				return -EINVAL;
			}
		} else if (a == "--no-overdrive") {
			cfg.no_overdrive = true;
		} else if (a == "--gaming") {
			cfg.gaming = true;
		} else if (a == "--no-gaming") {
			cfg.gaming = false;
		} else if (a == "--display") {
			cfg.display = true;
			no_display_explicit = false;
		} else if (a == "--no-display") {
			cfg.display = false;
			no_display_explicit = true;
		} else if (a == "--desktop") {
			cfg.desktop = true;
		} else if (a == "--no-desktop") {
			cfg.desktop = false;
		} else if (a == "--desktop-connector") {
			std::string v;
			if (!need_val("--desktop-connector", v))
				return -EINVAL;
			if (!is_valid_display_connector(v)) {
				err = "invalid --desktop-connector value '" + v +
				      "' (expected 1-31 characters from [A-Za-z0-9._-])";
				return -EINVAL;
			}
			cfg.desktop_connector = v;
		} else if (a == "--desktop-poll-ms") {
			std::string v;
			if (!need_val("--desktop-poll-ms", v))
				return -EINVAL;
			if (!parse_u32_range(v, kDisplayPollMsMin, kDisplayPollMsMax,
			                     cfg.desktop_poll_ms)) {
				err = "invalid --desktop-poll-ms value: " + v + " (expected " +
				      std::to_string(kDisplayPollMsMin) + "-" +
				      std::to_string(kDisplayPollMsMax) + ")";
				return -EINVAL;
			}
		} else if (a == "--slab-mib") {
			std::string v;
			if (!need_val("--slab-mib", v)) return -EINVAL;
			if (!parse_u32_range(v, 1u, 512u, cfg.slab_mib)) {
				err = "invalid --slab-mib value: " + v;
				return -EINVAL;
			}
			cfg.slab_mib_explicit = true;
		} else if (a == "--server") {
			std::string v;
			if (!need_val("--server", v)) return -EINVAL;
			server_explicit = true;
			if (v == "macrdna-serve" || v == "serve") {
				cfg.server_kind = ServiceServerKind::macrdnaServe;
			} else if (v == "loom-serve" || v == "loom") {
				cfg.server_kind = ServiceServerKind::LoomServe;
			} else if (v == "none") {
				cfg.server_kind = ServiceServerKind::None;
			} else {
				err = "unknown --server value '" + v + "' (expected macrdna-serve, loom-serve, or none)";
				return -EINVAL;
			}
		} else if (a == "--no-server") {
			server_explicit = true;
			cfg.server_kind = ServiceServerKind::None;
		} else if (a == "--model") {
			if (!need_val("--model", cfg.model_path)) return -EINVAL;
		} else if (a == "--mode") {
			if (!need_val("--mode", cfg.serve_mode)) return -EINVAL;
		} else if (a == "--host") {
			if (!need_val("--host", cfg.listen_host)) return -EINVAL;
		} else if (a == "--port") {
			std::string v;
			if (!need_val("--port", v)) return -EINVAL;
			uint32_t p = 0u;
			if (!parse_u32_range(v, 1u, 65535u, p)) {
				err = "invalid --port value: " + v;
				return -EINVAL;
			}
			cfg.listen_port = static_cast<uint16_t>(p);
		} else if (a == "--preset") {
			if (!need_val("--preset", cfg.loom_preset)) return -EINVAL;
		} else if (a == "--listen") {
			std::string v;
			if (!need_val("--listen", v)) return -EINVAL;
			if (!parse_listen_addr(v, cfg.listen_host, cfg.listen_port)) {
				err = "invalid --listen address '" + v + "' (expected HOST:PORT)";
				return -EINVAL;
			}
		} else if (a == "--dock-host") {
			if (!need_val("--dock-host", cfg.dock_host)) return -EINVAL;
		} else if (a == "--dock-fallback-host") {
			if (!need_val("--dock-fallback-host", cfg.dock_fallback_host)) return -EINVAL;
		} else if (a == "--dock-volume") {
			if (!need_val("--dock-volume", cfg.dock_volume)) return -EINVAL;
		} else if (a == "--dock-interval") {
			std::string v;
			if (!need_val("--dock-interval", v)) return -EINVAL;
			if (!parse_u32_range(v, 1u, 3600u, cfg.dock_interval)) {
				err = "invalid --dock-interval value: " + v;
				return -EINVAL;
			}
		} else if (a == "--no-dock") {
			cfg.dock_host.clear();
		} else {
			err = "unknown option: " + a;
			return -EINVAL;
		}
	}

	if (!server_explicit && !cfg.model_path.empty())
		cfg.server_kind = ServiceServerKind::macrdnaServe;

	if (cfg.desktop) {
		if (no_display_explicit) {
			err = "--desktop requires the display engine; it conflicts with "
			      "--no-display";
			return -EINVAL;
		}
		cfg.display = true;
	}
	/* Under --gaming only explicitly passed slab flags are compared; macrdnad raises a
	 * too-small max to the initial count on its own. */
	if (!cfg.gaming || (cfg.slabs_explicit && cfg.max_slabs_explicit)) {
		if (cfg.max_slabs < cfg.slabs) {
			err = "--max-slabs must be >= --slabs";
			return -EINVAL;
		}
	}
	if (cfg.server_kind != ServiceServerKind::None && cfg.model_path.empty()) {
		err = "--model PATH is required when a model server is enabled (or pass --no-server)";
		return -EINVAL;
	}

	/* Every value lands in a LaunchAgent plist: refuse what a plist value may not hold. */
	if (!plist_values_safe({{"--socket", cfg.socket_path},
	                        {"--model", cfg.model_path},
	                        {"--mode", cfg.serve_mode},
	                        {"--host/--listen", cfg.listen_host},
	                        {"--preset", cfg.loom_preset},
	                        {"--dock-host", cfg.dock_host},
	                        {"--dock-fallback-host", cfg.dock_fallback_host},
	                        {"--dock-volume", cfg.dock_volume}},
	                       err))
		return -EINVAL;
	for (const auto &extra : cfg.extra_server_args) {
		if (!plist_values_safe({{"a model server argument", extra}}, err))
			return -EINVAL;
	}
	return 0;
}

int render_macrdnad_plist(const InstallPaths &raw_paths, const ServiceInstallConfig &cfg,
                          const std::string &logs_dir, std::string &out, std::string &err)
{
	out.clear();
	err.clear();
	if (!plist_values_safe({{"--socket", cfg.socket_path}, {"the log directory", logs_dir}},
	                       err))
		return -EINVAL;
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	PlistSpec spec;
	spec.label        = kLabelmacrdnad;
	spec.working_dir  = paths.root;
	spec.launch_path  = launch_agent_path(paths);
	spec.process_type = "Interactive";
	spec.exit_timeout = 30u;
	spec.log_path     = logs_dir + "/macrdnad.log";
	spec.program_args = {
		find_libexec_binary(paths, "macrdnad"),
		"--socket",
		cfg.socket_path,
	};
	/* --gaming first: macrdnad applies flags in order, so explicit slab flags that
	 * follow override the gaming preset. Without --gaming the 8/16/64 defaults apply. */
	if (cfg.gaming)
		spec.program_args.push_back("--gaming");
	if (!cfg.gaming || cfg.slabs_explicit) {
		spec.program_args.push_back("--slabs");
		spec.program_args.push_back(std::to_string(cfg.slabs));
	}
	if (!cfg.gaming || cfg.max_slabs_explicit) {
		spec.program_args.push_back("--max-slabs");
		spec.program_args.push_back(std::to_string(cfg.max_slabs));
	}
	if (!cfg.gaming || cfg.slab_mib_explicit) {
		spec.program_args.push_back("--slab-mib");
		spec.program_args.push_back(std::to_string(cfg.slab_mib));
	}
	if (cfg.display || cfg.desktop)
		spec.program_args.push_back("--display");
	if (cfg.power_limit_w > 0u) {
		spec.program_args.push_back("--power-limit");
		spec.program_args.push_back(std::to_string(cfg.power_limit_w));
	}
	if (cfg.no_overdrive)
		spec.program_args.push_back("--no-overdrive");
	for (const char *name : {"MACRDNA_TINYGPU_APP", "MACRDNA_FW_DIR", "MACRDNA_POWER_CONFIG",
	                         "XDG_CONFIG_HOME", "XDG_DATA_HOME"}) {
		if (const char *val = std::getenv(name); val && val[0] != '\0')
			spec.env_vars.emplace_back(name, val);
	}
	return render_checked_plist(spec, out, err);
}

int render_macrdna_serve_plist(const InstallPaths &raw_paths, const ServiceInstallConfig &cfg,
                               const std::string &logs_dir, std::string &out, std::string &err)
{
	out.clear();
	err.clear();
	if (!plist_values_safe({{"--socket", cfg.socket_path},
	                        {"--model", cfg.model_path},
	                        {"--mode", cfg.serve_mode},
	                        {"--host/--listen", cfg.listen_host},
	                        {"the log directory", logs_dir}},
	                       err))
		return -EINVAL;
	for (const auto &extra : cfg.extra_server_args) {
		if (!plist_values_safe({{"a model server argument", extra}}, err))
			return -EINVAL;
	}
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	PlistSpec spec;
	spec.label        = kLabelServe;
	spec.working_dir  = paths.root;
	spec.launch_path  = launch_agent_path(paths);
	spec.process_type = "Interactive";
	spec.exit_timeout = 30u;
	spec.log_path     = logs_dir + "/macrdna-serve.log";
	spec.env_vars.emplace_back("MACRDNA_SOCKET", cfg.socket_path);
	const std::string hip_lib = find_hip_library(paths);
	if (!hip_lib.empty())
		spec.env_vars.emplace_back("MACRDNA_HIP_LIB", hip_lib);
	const std::string hsaco = find_hsaco_file(paths);
	if (!hsaco.empty())
		spec.env_vars.emplace_back("MACRDNA_HSACO", hsaco);
	if (const char *scope_dir = std::getenv("MACRDNA_SCOPE_DIR"); scope_dir && scope_dir[0] != '\0')
		spec.env_vars.emplace_back("MACRDNA_SCOPE_DIR", scope_dir);

	std::vector<std::string> serve_flags = {"--model", cfg.model_path};
	if (!cfg.serve_mode.empty()) {
		serve_flags.push_back("--mode");
		serve_flags.push_back(cfg.serve_mode);
	}
	serve_flags.push_back("--host");
	serve_flags.push_back(cfg.listen_host);
	serve_flags.push_back("--port");
	serve_flags.push_back(std::to_string(cfg.listen_port));
	for (const auto &extra : cfg.extra_server_args)
		serve_flags.push_back(extra);

	const std::string llama_bin = paths.root + "/apps/llama/bin/llama-server";
	spec.program_args = {
		"/bin/sh",
		"-c",
		kWaitAndExecScript,
		"llama-server-launch",
		macrdna_cli_binary_path(paths),
		cfg.socket_path,
		kLabelServe,
		llama_bin,
	};
	for (const auto &arg : serve_flags)
		spec.program_args.push_back(arg);

	return render_checked_plist(spec, out, err);
}

int render_loom_serve_plist(const InstallPaths &raw_paths, const ServiceInstallConfig &cfg,
                            const std::string &logs_dir, std::string &out, std::string &err)
{
	out.clear();
	err.clear();
	if (!plist_values_safe({{"--socket", cfg.socket_path},
	                        {"--model", cfg.model_path},
	                        {"--preset", cfg.loom_preset},
	                        {"--host/--listen", cfg.listen_host},
	                        {"the log directory", logs_dir}},
	                       err))
		return -EINVAL;
	for (const auto &extra : cfg.extra_server_args) {
		if (!plist_values_safe({{"a model server argument", extra}}, err))
			return -EINVAL;
	}
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	PlistSpec spec;
	spec.label        = kLabelLoomServe;
	spec.working_dir  = paths.root;
	spec.launch_path  = launch_agent_path(paths);
	spec.process_type = "Interactive";
	spec.exit_timeout = 30u;
	spec.log_path     = logs_dir + "/loom-serve.log";
	spec.env_vars.emplace_back("MACRDNA_SOCKET", cfg.socket_path);

	spec.program_args = {
		"/bin/sh",
		"-c",
		kWaitAndExecScript,
		"loom-serve-launch",
		macrdna_cli_binary_path(paths),
		cfg.socket_path,
		kLabelLoomServe,
		find_libexec_binary(paths, "loom-serve"),
		"--model=" + cfg.model_path,
		"--preset=" + cfg.loom_preset,
		"--device=amdgpu://?completion_spin_ns=4294967295",
		"--pool_backing=fixed",
		"--listen=" + format_host_port(cfg.listen_host, cfg.listen_port),
	};
	for (const auto &extra : cfg.extra_server_args)
		spec.program_args.push_back(extra);

	return render_checked_plist(spec, out, err);
}

int render_dock_agent_plist(const InstallPaths &raw_paths, const ServiceInstallConfig &cfg,
                            const std::string &logs_dir, std::string &out, std::string &err)
{
	out.clear();
	err.clear();
	if (!plist_values_safe({{"--dock-host", cfg.dock_host},
	                        {"--dock-fallback-host", cfg.dock_fallback_host},
	                        {"--dock-volume", cfg.dock_volume},
	                        {"--socket", cfg.socket_path},
	                        {"--host/--listen", cfg.listen_host},
	                        {"the log directory", logs_dir}},
	                       err))
		return -EINVAL;
	const std::string python_bin = find_python3_bin();
	if (!plist_values_safe(
		    {{"the python3 path (MACRDNA_PYTHON, HOMEBREW_PREFIX, or PATH)", python_bin}},
		    err))
		return -EINVAL;
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	PlistSpec spec;
	spec.label        = kLabelDockAgent;
	spec.working_dir  = paths.root;
	spec.launch_path  = launch_agent_path(paths);
	spec.process_type = "Background";
	spec.exit_timeout = 10u;
	spec.log_path     = logs_dir + "/dock-agent.log";
	spec.env_vars.emplace_back("PYTHONUNBUFFERED", "1");

	std::string server_url;
	if (cfg.server_kind != ServiceServerKind::None)
		server_url = listen_to_client_url(cfg.listen_host, cfg.listen_port);

	spec.program_args = {
		python_bin,
		find_libexec_binary(paths, "macrdna_dock_agent.py"),
		"--host",
		cfg.dock_host,
	};
	if (!cfg.dock_fallback_host.empty()) {
		spec.program_args.push_back("--fallback-host");
		spec.program_args.push_back(cfg.dock_fallback_host);
	}
	if (!cfg.dock_volume.empty()) {
		spec.program_args.push_back("--volume");
		spec.program_args.push_back(cfg.dock_volume);
	}
	spec.program_args.push_back("--socket");
	spec.program_args.push_back(cfg.socket_path);
	spec.program_args.push_back("--macrdna-stat");
	spec.program_args.push_back(find_libexec_binary(paths, "macrdna-stat"));
	spec.program_args.push_back("--loom-url");
	spec.program_args.push_back(server_url);
	spec.program_args.push_back("--interval");
	spec.program_args.push_back(std::to_string(cfg.dock_interval));

	return render_checked_plist(spec, out, err);
}

int render_display_agent_plist(const InstallPaths &raw_paths, const ServiceInstallConfig &cfg,
                               const std::string &logs_dir, std::string &out, std::string &err)
{
	out.clear();
	err.clear();
	if (!plist_values_safe({{"--socket", cfg.socket_path},
	                        {"--desktop-connector", cfg.desktop_connector},
	                        {"the log directory", logs_dir}},
	                       err))
		return -EINVAL;
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	PlistSpec spec;
	spec.label = kLabelDisplayAgent;
	spec.working_dir = paths.root;
	spec.launch_path = launch_agent_path(paths);
	spec.process_type = "Interactive";
	spec.exit_timeout = 10u;
	spec.log_path = logs_dir + "/display-agent.log";
	spec.program_args = {
		find_libexec_binary(paths, "macrdna-display-agent"),
		"--socket",
		cfg.socket_path,
		"--connector",
		cfg.desktop_connector,
		"--poll-ms",
		std::to_string(cfg.desktop_poll_ms),
	};
	return render_checked_plist(spec, out, err);
}

int cmd_logs(const InstallPaths & /*paths*/, const std::vector<std::string> &args)
{
	std::string target = "all";
	uint32_t lines = 80u;
	bool follow = false;

	for (size_t i = 0u; i < args.size(); ++i) {
		const std::string &a = args[i];
		if (a == "-h" || a == "--help") {
			print_logs_usage();
			return 0;
		} else if (a == "-f" || a == "--follow") {
			follow = true;
		} else if (a == "-n" || a == "--lines") {
			if (i + 1u >= args.size()) {
				std::fprintf(stderr, "macrdna logs: %s requires a value\n", a.c_str());
				return 2;
			}
			if (!parse_u32_range(args[++i], 1u, 100000u, lines)) {
				std::fprintf(stderr, "macrdna logs: invalid line count '%s'\n", args[i].c_str());
				return 2;
			}
		} else if (!a.empty() && a[0] != '-') {
			target = a;
		} else {
			std::fprintf(stderr, "macrdna logs: unknown option '%s'\n", a.c_str());
			return 2;
		}
	}

	const std::string logs_dir = default_logs_dir();
	std::vector<std::string> files;
	if (target == "all") {
		for (const char *name : {"macrdnad.log", "macrdna-serve.log", "loom-serve.log",
		                         "dock-agent.log", "display-agent.log"}) {
			std::string p = logs_dir + "/" + name;
			if (file_exists(p))
				files.push_back(std::move(p));
		}
	} else if (target == "macrdnad") {
		files.push_back(logs_dir + "/macrdnad.log");
	} else if (target == "serve" || target == "macrdna-serve") {
		files.push_back(logs_dir + "/macrdna-serve.log");
	} else if (target == "loom" || target == "loom-serve") {
		files.push_back(logs_dir + "/loom-serve.log");
	} else if (target == "dock" || target == "dock-agent") {
		files.push_back(logs_dir + "/dock-agent.log");
	} else if (target == "display" || target == "display-agent") {
		files.push_back(logs_dir + "/display-agent.log");
	} else {
		std::fprintf(stderr,
		             "macrdna logs: unknown service '%s' (expected "
		             "macrdnad|serve|loom-serve|dock-agent|display-agent|all)\n",
		             target.c_str());
		return 2;
	}

	std::vector<std::string> existing;
	for (const auto &f : files) {
		if (file_exists(f))
			existing.push_back(f);
	}
	if (existing.empty()) {
		std::fprintf(stderr, "macrdna logs: no log files found in %s\n", logs_dir.c_str());
		return 1;
	}

	std::vector<std::string> tail_args;
	tail_args.push_back("/usr/bin/tail");
	tail_args.push_back("-n");
	tail_args.push_back(std::to_string(lines));
	if (follow)
		tail_args.push_back("-f");
	for (const auto &f : existing)
		tail_args.push_back(f);

	std::vector<char *> cargv;
	cargv.reserve(tail_args.size() + 1u);
	for (const auto &s : tail_args)
		cargv.push_back(const_cast<char *>(s.c_str()));
	cargv.push_back(nullptr);

	::execv("/usr/bin/tail", cargv.data());
	std::fprintf(stderr, "macrdna logs: execv(/usr/bin/tail) failed: %s\n", std::strerror(errno));
	return 127;
}

int cmd_service(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_service_usage();
		return 0;
	}

	const std::string &sub = args[0];
	std::vector<std::string> rest(args.begin() + 1, args.end());

	if (sub == "logs")
		return cmd_logs(paths, rest);

	const std::string agents_dir = default_agents_dir();
	const std::string logs_dir   = default_logs_dir();
	const char *const kServicesUp[] = {kLabelmacrdnad, kLabelServe, kLabelLoomServe,
	                                   kLabelDockAgent, kLabelDisplayAgent};
	const char *const kServicesDown[] = {kLabelDisplayAgent, kLabelDockAgent, kLabelLoomServe,
	                                     kLabelServe, kLabelmacrdnad};

	if (sub == "install") {
		for (const auto &a : rest) {
			if (a == "-h" || a == "--help") {
				print_service_usage();
				return 0;
			}
			if (a == "--")
				break;
		}
		ServiceInstallConfig cfg;
		cfg.socket_path = default_socket_path();
		std::string err;
		if (parse_service_install_args(rest, cfg, err) != 0) {
			std::fprintf(stderr, "macrdna service install: %s\n", err.c_str());
			return 2;
		}

		const std::string macrdnad_bin = find_libexec_binary(paths, "macrdnad");
		if (::access(macrdnad_bin.c_str(), X_OK) != 0) {
			std::fprintf(stderr, "macrdna service install: macrdnad not found at %s\n", macrdnad_bin.c_str());
			return 1;
		}
		if (cfg.server_kind == ServiceServerKind::macrdnaServe) {
			const std::string bin = paths.root + "/apps/llama/bin/llama-server";
			if (::access(bin.c_str(), X_OK) != 0) {
				std::fprintf(stderr,
					     "macrdna service install: llama-server not found at %s "
					     "(install with: macrdna app install llama)\n",
					     bin.c_str());
				return 1;
			}
			if (!path_exists(cfg.model_path)) {
				std::fprintf(stderr, "macrdna service install: model path does not exist: %s\n",
					     cfg.model_path.c_str());
				return 1;
			}
		} else if (cfg.server_kind == ServiceServerKind::LoomServe) {
			const std::string bin = paths.root + "/apps/loom/bin/loom-serve";
			if (::access(bin.c_str(), X_OK) != 0) {
				std::fprintf(stderr,
					     "macrdna service install: loom-serve not found at %s "
					     "(install with: macrdna app install loom)\n",
					     bin.c_str());
				return 1;
			}
			if (!dir_exists(cfg.model_path)) {
				std::fprintf(stderr, "macrdna service install: loom-serve model directory does not exist: %s\n",
					     cfg.model_path.c_str());
				return 1;
			}
		}
		if (cfg.desktop) {
			const std::string agent_bin =
				find_libexec_binary(paths, "macrdna-display-agent");
			if (::access(agent_bin.c_str(), X_OK) != 0) {
				std::fprintf(stderr,
				             "macrdna service install: macrdna-display-agent not "
				             "found at %s (%s)\n",
				             agent_bin.c_str(), display_agent_missing_hint(paths));
				return 1;
			}
		}
		if (!cfg.dock_host.empty()) {
			std::fprintf(stderr,
				     "macrdna service install: --dock-host is not supported in standalone macrdna\n");
			return 2;
		}

		if (cfg.server_kind != ServiceServerKind::None && path_is_external_volume(cfg.model_path)) {
			std::fprintf(stderr,
				     "macrdna service install: warning: model path '%s' is under /Volumes/.\n"
				     "  External volumes may not be mounted immediately at login when launchd starts the agent.\n",
				     cfg.model_path.c_str());
		}

		/* Render every agent before touching launchd so a bad value leaves services as-is. */
		std::string macrdnad_xml;
		std::string server_xml;
		std::string dock_xml;
		std::string display_xml;
		int render_rc = render_macrdnad_plist(paths, cfg, logs_dir, macrdnad_xml, err);
		if (render_rc == 0 && cfg.server_kind == ServiceServerKind::macrdnaServe)
			render_rc =
				render_macrdna_serve_plist(paths, cfg, logs_dir, server_xml, err);
		else if (render_rc == 0 && cfg.server_kind == ServiceServerKind::LoomServe)
			render_rc = render_loom_serve_plist(paths, cfg, logs_dir, server_xml, err);
		if (render_rc == 0 && !cfg.dock_host.empty())
			render_rc = render_dock_agent_plist(paths, cfg, logs_dir, dock_xml, err);
		if (render_rc == 0 && cfg.desktop)
			render_rc =
				render_display_agent_plist(paths, cfg, logs_dir, display_xml, err);
		if (render_rc != 0) {
			std::fprintf(stderr, "macrdna service install: %s\n", err.c_str());
			return 1;
		}

		if (int rc = mkdir_p(agents_dir); rc != 0) {
			std::fprintf(stderr, "macrdna service install: cannot create %s: %s\n",
				     agents_dir.c_str(), std::strerror(-rc));
			return 1;
		}
		if (int rc = mkdir_p(logs_dir); rc != 0) {
			std::fprintf(stderr, "macrdna service install: cannot create %s: %s\n",
				     logs_dir.c_str(), std::strerror(-rc));
			return 1;
		}

		for (const char *lbl : kServicesDown)
			bootout_label(agents_dir, lbl);

		const std::string macrdnad_plist = plist_path_for(agents_dir, kLabelmacrdnad);
		if (int rc = write_text_file(macrdnad_plist, macrdnad_xml); rc != 0) {
			std::fprintf(stderr, "macrdna service install: failed to write %s: %s\n",
				     macrdnad_plist.c_str(), std::strerror(-rc));
			return 1;
		}
		std::printf("Wrote %s\n", macrdnad_plist.c_str());
		if (bootstrap_label(agents_dir, kLabelmacrdnad) != 0)
			return 1;

		if (cfg.server_kind == ServiceServerKind::macrdnaServe) {
			remove_label(agents_dir, kLabelLoomServe);
			const std::string p = plist_path_for(agents_dir, kLabelServe);
			if (int rc = write_text_file(p, server_xml); rc != 0) {
				std::fprintf(stderr, "macrdna service install: failed to write %s: %s\n",
					     p.c_str(), std::strerror(-rc));
				return 1;
			}
			std::printf("Wrote %s\n", p.c_str());
			if (bootstrap_label(agents_dir, kLabelServe) != 0)
				return 1;
		} else if (cfg.server_kind == ServiceServerKind::LoomServe) {
			remove_label(agents_dir, kLabelServe);
			const std::string p = plist_path_for(agents_dir, kLabelLoomServe);
			if (int rc = write_text_file(p, server_xml); rc != 0) {
				std::fprintf(stderr, "macrdna service install: failed to write %s: %s\n",
					     p.c_str(), std::strerror(-rc));
				return 1;
			}
			std::printf("Wrote %s\n", p.c_str());
			if (bootstrap_label(agents_dir, kLabelLoomServe) != 0)
				return 1;
		} else {
			remove_label(agents_dir, kLabelServe);
			remove_label(agents_dir, kLabelLoomServe);
		}

		if (!cfg.dock_host.empty()) {
			const std::string p = plist_path_for(agents_dir, kLabelDockAgent);
			if (int rc = write_text_file(p, dock_xml); rc != 0) {
				std::fprintf(stderr, "macrdna service install: failed to write %s: %s\n",
					     p.c_str(), std::strerror(-rc));
				return 1;
			}
			std::printf("Wrote %s\n", p.c_str());
			if (bootstrap_label(agents_dir, kLabelDockAgent) != 0)
				return 1;
		} else {
			remove_label(agents_dir, kLabelDockAgent);
		}

		if (cfg.desktop) {
			const std::string p = plist_path_for(agents_dir, kLabelDisplayAgent);
			if (int rc = write_text_file(p, display_xml); rc != 0) {
				std::fprintf(stderr,
				             "macrdna service install: failed to write %s: %s\n",
				             p.c_str(), std::strerror(-rc));
				return 1;
			}
			std::printf("Wrote %s\n", p.c_str());
			if (bootstrap_label(agents_dir, kLabelDisplayAgent) != 0)
				return 1;
			std::printf("Note: macOS may ask for Screen Recording permission the first "
			            "time the display agent runs.\n");
		} else {
			remove_label(agents_dir, kLabelDisplayAgent);
		}
		return 0;
	}

	if (sub == "uninstall") {
		for (const char *lbl : kServicesDown) {
			remove_label(agents_dir, lbl);
			std::printf("Removed %s\n", lbl);
		}
		return 0;
	}

	if (sub == "start") {
		for (const char *lbl : kServicesUp) {
			if (file_exists(plist_path_for(agents_dir, lbl))) {
				if (bootstrap_label(agents_dir, lbl) != 0)
					return 1;
				std::printf("Started %s\n", lbl);
			}
		}
		return 0;
	}

	if (sub == "stop") {
		for (const char *lbl : kServicesDown) {
			bootout_label(agents_dir, lbl);
			std::printf("Stopped %s\n", lbl);
		}
		return 0;
	}

	if (sub == "restart") {
		for (const char *lbl : kServicesDown)
			bootout_label(agents_dir, lbl);
		::sleep(1);
		for (const char *lbl : kServicesUp) {
			if (file_exists(plist_path_for(agents_dir, lbl))) {
				if (bootstrap_label(agents_dir, lbl) != 0)
					return 1;
				std::printf("Restarted %s\n", lbl);
			}
		}
		return 0;
	}

	if (sub == "status") {
		std::string sock = default_socket_path();
		for (size_t i = 0u; i < rest.size(); ++i) {
			if (rest[i] == "--socket" && i + 1u < rest.size())
				sock = rest[++i];
		}

		std::printf("=== launchd services ===\n");
		const std::string dom = gui_domain();
		std::string macrdnad_state = "not installed";
		for (const char *lbl : kServicesUp) {
			std::string out;
			if (run_cmd_capture({"/bin/launchctl", "print", dom + "/" + lbl}, out) == 0) {
				std::string state = extract_launchctl_field(out, "state");
				std::string pid   = extract_launchctl_field(out, "pid");
				if (std::strcmp(lbl, kLabelmacrdnad) == 0)
					macrdnad_state = state.empty() ? "unknown" : state;
				std::printf("  %-24s state=%-10s pid=%s\n",
					    lbl,
					    state.empty() ? "unknown" : state.c_str(),
					    pid.empty() ? "-" : pid.c_str());
			} else if (file_exists(plist_path_for(agents_dir, lbl))) {
				if (std::strcmp(lbl, kLabelmacrdnad) == 0)
					macrdnad_state = "installed (stopped)";
				std::printf("  %-24s installed (stopped)\n", lbl);
			} else {
				std::printf("  %-24s not installed\n", lbl);
			}
		}

		std::printf("=== macrdnad (%s) ===\n", sock.c_str());
		struct macrdna_telemetry_resp resp{};
		int rc = probe_macrdnad(sock, &resp);
		if (rc == 0) {
			double vram_used_gib  = static_cast<double>(resp.vram_used_bytes) / (1024.0 * 1024.0 * 1024.0);
			double vram_total_gib = static_cast<double>(resp.vram_total_bytes) / (1024.0 * 1024.0 * 1024.0);
			std::printf("  online  VRAM=%.2f/%.2f GiB  clients=%u\n",
				    vram_used_gib, vram_total_gib, resp.active_clients);
		} else {
			const bool egpu_detected = detect_amd_pcie_gpu_live();
			const std::string log_hint = extract_last_daemon_log_hint(
				read_tail_file(logs_dir + "/macrdnad.log", 8192u));
			const int errnum = (rc < 0) ? -rc : rc;
			if (!egpu_detected && macrdnad_state == "spawn scheduled") {
				std::printf("  offline (waiting for Thunderbolt AMD GPU; no AMD "
				            "PCIe device detected)\n");
			} else {
				std::printf("  offline (%s)\n", std::strerror(errnum));
			}
			if (!log_hint.empty())
				std::printf("  last log: %s\n", log_hint.c_str());
			if (!egpu_detected) {
				std::printf(
					"  next:     Plug in your Thunderbolt AMD GPU enclosure, "
					"or run 'macrdna doctor' / 'macrdna logs'.\n");
			} else {
				std::printf("  next:     Run 'macrdna doctor' and 'macrdna logs' "
				            "to inspect startup errors.\n");
			}
		}
		return 0;
	}

	std::fprintf(stderr, "macrdna service: unknown subcommand '%s'\nRun 'macrdna service --help' for usage.\n",
		     sub.c_str());
	return 2;
}

bool is_managed_service_loaded(const std::string &label)
{
	if (label.empty())
		return false;
	std::string ignored;
	return run_cmd_capture({"/bin/launchctl", "print", gui_domain() + "/" + label}, ignored) == 0;
}

std::vector<std::string> list_running_managed_servers()
{
	std::vector<std::string> out;
	for (const char *lbl : {kLabelLoomServe, kLabelServe}) {
		if (is_managed_service_loaded(lbl))
			out.emplace_back(lbl);
	}
	return out;
}

int stop_managed_service(const std::string &label)
{
	if (label.empty())
		return -EINVAL;
	bootout_label(default_agents_dir(), label.c_str());
	return is_managed_service_loaded(label) ? -ETIMEDOUT : 0;
}

int start_managed_service(const std::string &label)
{
	if (label.empty())
		return -EINVAL;
	const std::string agents_dir = default_agents_dir();
	const std::string plist = plist_path_for(agents_dir, label.c_str());
	if (!file_exists(plist))
		return -ENOENT;
	return bootstrap_label(agents_dir, label.c_str());
}

bool is_valid_display_connector(std::string_view connector)
{
	/* 31 characters: the wire connector field is 32 bytes including its NUL.
	 * Reject leading '-' so connector names can never be parsed as flags. */
	if (connector.empty() || connector.size() > 31u || connector.front() == '-')
		return false;
	for (char ch : connector) {
		const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
		                (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
		if (!ok)
			return false;
	}
	return true;
}

const char *display_agent_missing_hint(const InstallPaths &paths)
{
	return paths.mode == LayoutMode::InTree
	               ? "build with: make display-agent"
	               : "reinstall macrdna to restore libexec/macrdna/macrdna-display-agent";
}

const char *display_agent_service_label()
{
	return kLabelDisplayAgent;
}

int enable_display_agent_service(const InstallPaths &raw_paths, const std::string &socket_path,
                                 const std::string &connector, uint32_t poll_ms, std::string &err)
{
	err.clear();
	if (!is_valid_display_connector(connector)) {
		err = "invalid connector '" + connector +
		      "' (expected 1-31 characters from [A-Za-z0-9._-])";
		return -EINVAL;
	}
	if (poll_ms < kDisplayPollMsMin || poll_ms > kDisplayPollMsMax) {
		err = "poll interval must be " + std::to_string(kDisplayPollMsMin) + "-" +
		      std::to_string(kDisplayPollMsMax) + " ms";
		return -EINVAL;
	}
	const InstallPaths paths = resolve_stable_service_paths(raw_paths);
	const std::string agent_bin = find_libexec_binary(paths, "macrdna-display-agent");
	if (::access(agent_bin.c_str(), X_OK) != 0) {
		err = "macrdna-display-agent not found at " + agent_bin;
		return -ENOENT;
	}

	const std::string agents_dir = default_agents_dir();
	const std::string logs_dir = default_logs_dir();

	ServiceInstallConfig cfg;
	cfg.socket_path = socket_path;
	cfg.desktop = true;
	cfg.desktop_connector = connector;
	cfg.desktop_poll_ms = poll_ms;
	std::string display_xml;
	if (int rc = render_display_agent_plist(paths, cfg, logs_dir, display_xml, err); rc != 0)
		return rc;

	if (int rc = mkdir_p(agents_dir); rc != 0) {
		err = "cannot create " + agents_dir + ": " + std::strerror(-rc);
		return rc;
	}
	if (int rc = mkdir_p(logs_dir); rc != 0) {
		err = "cannot create " + logs_dir + ": " + std::strerror(-rc);
		return rc;
	}

	const std::string plist = plist_path_for(agents_dir, kLabelDisplayAgent);
	if (int rc = write_text_file(plist, display_xml); rc != 0) {
		err = "failed to write " + plist + ": " + std::strerror(-rc);
		return rc;
	}
	if (bootstrap_label(agents_dir, kLabelDisplayAgent) != 0) {
		err = std::string("launchctl could not start ") + kLabelDisplayAgent;
		return -EIO;
	}
	return 0;
}

int disable_display_agent_service(std::string &err)
{
	err.clear();
	const std::string agents_dir = default_agents_dir();
	remove_label(agents_dir, kLabelDisplayAgent);
	if (is_managed_service_loaded(kLabelDisplayAgent)) {
		err = std::string(kLabelDisplayAgent) + " is still loaded";
		return -ETIMEDOUT;
	}
	return 0;
}

std::string extract_last_daemon_log_hint(const std::string &log_tail)
{
	std::vector<std::string> lines;
	size_t pos = 0u;
	while (pos <= log_tail.size()) {
		size_t nl = log_tail.find('\n', pos);
		std::string_view raw = (nl == std::string::npos)
		                               ? std::string_view(log_tail).substr(pos)
		                               : std::string_view(log_tail).substr(pos, nl - pos);
		std::string cleaned = sanitize_single_line(raw);
		if (!cleaned.empty())
			lines.push_back(std::move(cleaned));
		if (nl == std::string::npos)
			break;
		pos = nl + 1u;
	}
	for (size_t i = lines.size(); i > 0u; --i) {
		const std::string &line = lines[i - 1u];
		if (!is_daemon_banner_line(line))
			return line;
	}
	return {};
}

std::string format_daemon_offline_summary(const std::string &sock_path, int probe_err,
                                          const std::string &service_state,
                                          const std::string &log_hint, bool egpu_detected)
{
	const int errnum = (probe_err < 0) ? -probe_err : probe_err;
	const char *emsg = (errnum > 0) ? std::strerror(errnum) : "offline";
	std::ostringstream oss;
	oss << "macrdnad is offline (" << sock_path << ": " << emsg << ")\n";
	if (service_state == "spawn scheduled") {
		if (!egpu_detected) {
			oss << "  service:  " << kLabelmacrdnad
			    << " (waiting to respawn; no AMD GPU detected on PCIe)\n";
		} else {
			oss << "  service:  " << kLabelmacrdnad
			    << " (waiting to respawn; launchd ThrottleInterval)\n";
		}
	} else if (service_state == "installed (stopped)") {
		oss << "  service:  " << kLabelmacrdnad
		    << " installed (stopped; run 'macrdna service start')\n";
	} else if (service_state.empty() || service_state == "not installed") {
		oss << "  service:  " << kLabelmacrdnad
		    << " not installed (run 'macrdna service install' or 'macrdna daemon')\n";
	} else {
		oss << "  service:  " << kLabelmacrdnad << " (" << service_state << ")\n";
	}
	if (!log_hint.empty())
		oss << "  last log: " << log_hint << "\n";
	if (!egpu_detected) {
		oss << "  next:     Plug in your Thunderbolt AMD GPU enclosure, or run 'macrdna "
		       "doctor' / 'macrdna logs'.\n";
	} else {
		oss << "  next:     Run 'macrdna doctor' and 'macrdna logs' to inspect startup "
		       "errors.\n";
	}
	return oss.str();
}

std::string describe_daemon_offline(const std::string &sock_path, int probe_err)
{
	const std::string state = query_macrdnad_service_state(default_agents_dir());
	const std::string log_hint = extract_last_daemon_log_hint(
		read_tail_file(default_logs_dir() + "/macrdnad.log", 8192u));
	const bool egpu_detected = detect_amd_pcie_gpu_live();
	return format_daemon_offline_summary(sock_path, probe_err, state, log_hint, egpu_detected);
}

} /* namespace macrdna::cli */

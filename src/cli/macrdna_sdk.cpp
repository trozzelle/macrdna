/*
 * macrdna CLI: src/cli/macrdna_sdk.cpp
 */
#include "cli/macrdna_sdk.h"

#include <cstdio>
#include <string>

namespace macrdna::cli {
namespace {

std::string sh_quote(const std::string &s)
{
	std::string out;
	out.reserve(s.size() + 2u);
	out.push_back('\'');
	for (char c : s) {
		if (c == '\'')
			out += "'\\''";
		else
			out.push_back(c);
	}
	out.push_back('\'');
	return out;
}

void print_sdk_usage()
{
	std::printf(
		"Usage: macrdna sdk <prefix|env>\n"
		"\n"
		"Subcommands:\n"
		"  prefix    Print the resolved macrdna installation prefix\n"
		"  env       Print POSIX shell exports for pkg-config, CMake, Vulkan ICD, and ROCm\n");
}

} /* namespace */

std::string format_sdk_env_sh(const InstallPaths &paths)
{
	std::string out;
	std::string prefix = paths.root;
	std::string pc_dir = (paths.mode == LayoutMode::Installed)
				 ? (paths.lib_dir + "/pkgconfig")
				 : (paths.root + "/build/libdrm-mlg/lib/pkgconfig");
	std::string vk_icd = find_vulkan_icd(paths);
	std::string rocm = paths.rocm_sysroot;
	std::string hip_lib = find_hip_library(paths);

	out += "export MACRDNA_HOME=" + sh_quote(prefix) + "\n";
	out += "export MACRDNA_SOCKET=" + sh_quote(default_socket_path()) + "\n";
	out += "export PKG_CONFIG_PATH=" + sh_quote(pc_dir) + "${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}\n";
	out += "export CMAKE_PREFIX_PATH=" + sh_quote(prefix) + "${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}\n";
	if (!vk_icd.empty())
		out += "export VK_ICD_FILENAMES=" + sh_quote(vk_icd) + "\n";
	if (!rocm.empty())
		out += "export ROCM_PATH=" + sh_quote(rocm) + "\n";
	if (!hip_lib.empty())
		out += "export MACRDNA_HIP_LIB=" + sh_quote(hip_lib) + "\n";
	return out;
}

int cmd_sdk(const InstallPaths &paths, const std::vector<std::string> &args)
{
	if (args.empty() || args[0] == "-h" || args[0] == "--help") {
		print_sdk_usage();
		return 0;
	}
	if (args[0] == "prefix") {
		std::printf("%s\n", paths.root.c_str());
		return 0;
	}
	if (args[0] == "env") {
		std::string s = format_sdk_env_sh(paths);
		std::fwrite(s.data(), 1, s.size(), stdout);
		return 0;
	}
	std::fprintf(stderr, "macrdna sdk: unknown subcommand '%s' (expected prefix or env)\n",
		     args[0].c_str());
	return 2;
}

} /* namespace macrdna::cli */

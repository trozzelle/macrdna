class Macrdna < Formula
  desc "Zero-SIP userspace AMD RDNA GPU driver, SDK, and runtimes for Apple Silicon Macs over Thunderbolt"
  homepage "https://github.com/trozzelle/macrdna"
  url "https://github.com/trozzelle/macrdna/releases/download/v0.1.0/macrdna-0.1.0-macos-arm64.tar.gz"
  sha256 "0000000000000000000000000000000000000000000000000000000000000000"
  version "0.1.0"
  # Original macrdna source is MIT; the prebuilt archive bundles GPL-2.0-only macrdnad,
  # Apache-2.0 WITH LLVM-exception libamdhip64, NCSA ROCm device libs, and
  # redistributable AMD microcode firmware (LICENSE.amdgpu). See share/macrdna/licenses/.
  license :cannot_represent

  depends_on macos: :sequoia
  depends_on arch: :arm64

  def install
    libexec.install Dir["*"]
    bin.install_symlink libexec/"bin/macrdna" => "macrdna"
    bin.install_symlink libexec/"bin/macrdna-stat" => "macrdna-stat"
    bin.install_symlink libexec/"bin/macrdna-hipcc" => "macrdna-hipcc"
  end

  def caveats
    <<~EOS
      macrdna needs the unmodified Apple-signed TinyGPU.app (SIP stays enabled):
        macrdna runtime install tinygpu
        macrdna doctor
        macrdna service install

      Build against the SDK:
        eval "$(macrdna sdk env)"

      Optional apps (llama.cpp, stable-diffusion.cpp, loom-serve) are opt-in:
        macrdna app install llama
    EOS
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/macrdna version")
    assert_predicate libexec/"lib/pkgconfig/macrdna-metal.pc", :exist?
  end
end

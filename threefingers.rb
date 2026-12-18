class Threefingers < Formula
  desc "Ultra-lightweight 3-finger tap & click to middle click for macOS trackpads"
  homepage "https://github.com/geongeorge/threefingers"
  url "https://github.com/geongeorge/threefingers/releases/download/v2.0.2/threefingers-v2.0.2.tar.gz"
  sha256 "0f01528cf000ba34bcd3ee86f3fd691116144ef09afbfeee26959c1781627da7"
  version "2.0.2"

  depends_on :macos

  def install
    bin.install "threefingers"
  end

  def caveats
    <<~EOS
      Start at login with brew services start threefingers
      Enable threefingers in System Settings > Privacy & Security > Accessibility.
      Then run brew services restart threefingers

      If the entry is missing or stale after an upgrade, remove the old entry
      and drag the file selected by this command into Accessibility.
        open -R "#{bin}/threefingers"
    EOS
  end

  service do
    run [opt_bin/"threefingers", "daemon"]
    keep_alive true
    process_type :interactive
    require_root false
    log_path var/"log/threefingers.log"
    error_log_path var/"log/threefingers.error.log"
  end

  test do
    system "/usr/bin/codesign", "--verify", "--strict", "--all-architectures", bin/"threefingers"
    assert_match "ThreeFingers v#{version}", shell_output("#{bin}/threefingers --version")
    assert_match "3-finger tap & click to middle click", shell_output("#{bin}/threefingers --help")
  end
end

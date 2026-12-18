class Threefingers < Formula
  desc "Ultra-lightweight 3-finger tap & click to middle click for macOS trackpads"
  homepage "https://github.com/geongeorge/threefingers"
  url "https://github.com/geongeorge/threefingers/releases/download/v2.0.0/threefingers-v2.0.0.tar.gz"
  sha256 "fe4bcf94e363b6b1ba2f4ab97c99f812d0a8bfdd145960d78cdb4b557f9fdfef"
  version "2.0.0"

  depends_on :macos

  def install
    bin.install "threefingers"
  end

  def post_install
    puts ""
    puts "🎉 ThreeFingers installed successfully!"
    puts ""
    puts "🚀 Next steps:"
    puts "1. Grant permissions: threefingers setup"
    puts "2. Start/restart service: brew services restart threefingers"
    puts ""
    puts "💡 Supports both 3-finger tap and 3-finger physical click (+ middle-click drag)."
  end

  service do
    run [opt_bin/"threefingers", "daemon"]
    keep_alive true
    require_root false
    log_path var/"log/threefingers.log"
    error_log_path var/"log/threefingers.error.log"
  end

  test do
    assert_match "ThreeFingers v#{version}", shell_output("#{bin}/threefingers --version")
    assert_match "3-finger tap & click to middle click", shell_output("#{bin}/threefingers --help")
  end
end

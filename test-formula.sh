#!/bin/bash

# ThreeFingers Homebrew Formula Tester
# Tests the standalone universal binary formula locally before publishing

set -e

VERSION="${1:-2.0.0}"
TARBALL="./dist-brew/threefingers-v${VERSION}.tar.gz"

echo "🧪 Testing ThreeFingers Homebrew Formula (v${VERSION})"
echo "====================================================="

if [ ! -f "$TARBALL" ]; then
    echo "📦 Tarball not found, creating..."
    ./create-release.sh "${VERSION}"
fi

SHA256=$(shasum -a 256 "${TARBALL}" | cut -d' ' -f1)

echo "🌐 Starting local HTTP server for testing..."
lsof -ti:8080 | xargs kill -9 2>/dev/null || true

cd ./dist-brew
python3 -m http.server 8080 &
SERVER_PID=$!
trap 'kill $SERVER_PID 2>/dev/null || true; rm -f ./threefingers-local.rb*' EXIT
sleep 2

cat > ./threefingers-local.rb << EOF
class ThreefingersLocal < Formula
  desc "Ultra-lightweight 3-finger tap & click to middle click for macOS trackpads"
  homepage "https://github.com/geongeorge/threefingers"
  url "http://localhost:8080/threefingers-v${VERSION}.tar.gz"
  sha256 "${SHA256}"
  version "${VERSION}"

  depends_on :macos

  def install
    bin.install "threefingers"
  end

  service do
    run [opt_bin/"threefingers", "daemon"]
    keep_alive true
    require_root false
    log_path var/"log/threefingers-local.log"
    error_log_path var/"log/threefingers-local.error.log"
  end

  test do
    assert_match "ThreeFingers v#{version}", shell_output("#{bin}/threefingers --version")
    assert_match "3-finger tap & click to middle click", shell_output("#{bin}/threefingers --help")
  end
end
EOF

echo "🔧 Running: brew install --formula ./threefingers-local.rb"
brew install --formula ./threefingers-local.rb

echo "✅ Installation successful!"
threefingers --version
threefingers --help | head -5
echo "🎉 Formula test passed!"

#!/bin/bash

# ThreeFingers Release Creator
# Creates a standalone universal tarball suitable for Homebrew distribution

set -e

APP_VERSION=$(awk '/^#define APP_VERSION / { gsub(/"/, "", $3); print $3 }' threefingers/main.c)
VERSION="${1:-$APP_VERSION}"

if ! [[ $VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "❌ Invalid version format: $VERSION"
    echo "💡 Use format: X.Y.Z (e.g., 2.0.0)"
    echo "📋 Usage: $0 [version]"
    exit 1
fi

if [[ "$VERSION" != "$APP_VERSION" ]]; then
    echo "Version $VERSION does not match APP_VERSION $APP_VERSION in threefingers/main.c" >&2
    exit 1
fi

RELEASE_NAME="threefingers-v${VERSION}"
BREW_DIST_DIR="./dist-brew"
TEMP_DIR="${BREW_DIST_DIR}/${RELEASE_NAME}"

echo "🚀 Creating ThreeFingers release v${VERSION}..."

echo "🔨 Building standalone universal binary..."
make clean && make package

rm -rf "${BREW_DIST_DIR}"
mkdir -p "${TEMP_DIR}"

echo "📦 Copying release files..."
cp dist/threefingers "${TEMP_DIR}/"
cp Readme.md "${TEMP_DIR}/README.md"

echo "🗜️  Creating tarball..."
cd "${BREW_DIST_DIR}"
tar -czf "${RELEASE_NAME}.tar.gz" "${RELEASE_NAME}/"
cd ..

TARBALL_PATH="${BREW_DIST_DIR}/${RELEASE_NAME}.tar.gz"
SHA256=$(shasum -a 256 "${TARBALL_PATH}" | cut -d' ' -f1)

echo ""
echo "✅ Release created successfully!"
echo "📁 Tarball: ${TARBALL_PATH}"
echo "🔐 SHA256:  ${SHA256}"
echo ""

FORMULA_FILE="./threefingers.rb"
if [ -f "$FORMULA_FILE" ]; then
    sed -i.bak "s|url \".*\"|url \"https://github.com/geongeorge/threefingers/releases/download/v${VERSION}/${RELEASE_NAME}.tar.gz\"|g" "$FORMULA_FILE"
    sed -i.bak "s|sha256 \".*\"|sha256 \"${SHA256}\"|g" "$FORMULA_FILE"
    sed -i.bak "s|version \".*\"|version \"${VERSION}\"|g" "$FORMULA_FILE"
    rm -f "${FORMULA_FILE}.bak"
    echo "✅ Updated ${FORMULA_FILE}"
fi

echo ""
echo "📋 Next steps:"
echo "1. Upload ${TARBALL_PATH} to GitHub Releases (tag v${VERSION})"
echo "2. Copy ${FORMULA_FILE} to your Homebrew tap repo and push"
echo "3. Test with: brew upgrade threefingers"

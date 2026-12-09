// Round-trip tests for the PKG/PFS package parsers.
//
// A synthetic PS5-style package is built in memory: a PFS image (superblock,
// inode table, root directory, file data) wrapped in a PKG "CNT" container.
// The parser must recognize it, and extraction must reproduce the file tree
// with the original bytes - the path a launcher install takes.

#include "package/pkgParser.h"
#include "package/pfsParser.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kBlockSize = 0x10000;
constexpr uint64_t kNumBlocks = 16;
constexpr uint64_t kPkgBodyOffset = 0x200;

template <typename T>
void WriteLe(std::vector<uint8_t>& image, uint64_t offset, T value) {
    std::memcpy(image.data() + offset, &value, sizeof(value));
}

// Minimal D32 inode record at a raw image offset.
void WriteInodeAt(std::vector<uint8_t>& image, uint64_t offset, uint32_t number, uint16_t mode,
                  uint32_t size, int32_t data_block) {
    WriteLe<uint32_t>(image, offset + 0x00, number);
    WriteLe<uint16_t>(image, offset + 0x04, mode);
    WriteLe<uint32_t>(image, offset + 0x10, 0);
    WriteLe<uint32_t>(image, offset + 0x18, size);
    WriteLe<int32_t>(image, offset + 0x20, data_block);
}

void WriteDirent(std::vector<uint8_t>& image, uint64_t& pos, uint32_t type, uint32_t inode,
                 const std::string& name) {
    const uint32_t name_size = static_cast<uint32_t>(name.size()) + 1;
    WriteLe<uint32_t>(image, pos + 0, type);
    WriteLe<uint32_t>(image, pos + 4, inode);
    WriteLe<uint32_t>(image, pos + 8, name_size);
    WriteLe<uint32_t>(image, pos + 12, 0);
    std::memcpy(image.data() + pos + 16, name.c_str(), name_size);
    pos += 16 + ((name_size + 7) & ~7u);
}

std::vector<uint8_t> MakeEboot() {
    // Enough of an ELF header for the carve fallback to recognize it too.
    std::vector<uint8_t> elf(0x1000, 0);
    elf[0] = 0x7F;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2; // 64-bit
    return elf;
}

std::vector<uint8_t> MakePfsImage(const std::vector<uint8_t>& eboot) {
    std::vector<uint8_t> image(kNumBlocks * kBlockSize, 0);

    // Superblock (block 0): version 1, format magic, D32 inodes, 64 KiB blocks.
    WriteLe<uint64_t>(image, 0x00, 1);
    WriteLe<uint64_t>(image, 0x08, Libs::Firmware::PFS_FORMAT_MAGIC);
    WriteLe<uint16_t>(image, 0x1C, 0);
    WriteLe<uint32_t>(image, 0x20, kBlockSize);
    WriteLe<uint64_t>(image, 0x28, kNumBlocks);
    WriteLe<uint64_t>(image, 0x30, 8);
    WriteLe<uint64_t>(image, 0x38, kNumBlocks);
    WriteLe<uint64_t>(image, 0x48, 2);

    // Inode table starts at block 1, records packed consecutively (stride 0xA8).
    const uint64_t table = 1 * kBlockSize;
    const uint64_t stride = 0xA8;
    WriteInodeAt(image, table + 0 * stride, 1, Libs::Firmware::INODE_MODE_FILE, 4, 6); // dummy
    WriteInodeAt(image, table + 1 * stride, 2, Libs::Firmware::INODE_MODE_DIR, kBlockSize,
                 5); // root
    WriteInodeAt(image, table + 2 * stride, 3, Libs::Firmware::INODE_MODE_FILE,
                 static_cast<uint32_t>(eboot.size()), 6); // eboot.bin

    // Root directory data (block 5): ".", "..", then eboot.bin.
    uint64_t pos = 5 * kBlockSize;
    WriteDirent(image, pos, Libs::Firmware::DIRENT_TYPE_DOT, 2, ".");
    WriteDirent(image, pos, Libs::Firmware::DIRENT_TYPE_DOTDOT, 2, "..");
    WriteDirent(image, pos, Libs::Firmware::DIRENT_TYPE_FILE, 3, "eboot.bin");

    // File data (block 6).
    std::memcpy(image.data() + 6 * kBlockSize, eboot.data(), eboot.size());

    return image;
}

std::vector<uint8_t> MakePkg(const std::vector<uint8_t>& pfs_image) {
    std::vector<uint8_t> pkg(kPkgBodyOffset + pfs_image.size(), 0);

    // CNT header, big-endian fields (0x7F 43 4E 54 = "\x7FCNT").
    const uint8_t magic[4] = {0x7F, 0x43, 0x4E, 0x54};
    std::memcpy(pkg.data(), magic, 4);
    const auto be32 = [](uint32_t v) {
        return std::array<uint8_t, 4> {static_cast<uint8_t>(v >> 24),
                                      static_cast<uint8_t>(v >> 16),
                                      static_cast<uint8_t>(v >> 8),
                                      static_cast<uint8_t>(v)};
    };
    auto body_offset = be32(static_cast<uint32_t>(kPkgBodyOffset));
    auto body_size   = be32(static_cast<uint32_t>(pfs_image.size()));
    std::memcpy(pkg.data() + 0x24, body_offset.data(), 4);
    std::memcpy(pkg.data() + 0x2C, body_size.data(), 4);
    const char content_id[] = "TEST00000-CUSA00000_00-SYNTHETIC0000";
    std::memcpy(pkg.data() + 0x40, content_id, std::min(sizeof(content_id), size_t {36}));

    std::memcpy(pkg.data() + kPkgBodyOffset, pfs_image.data(), pfs_image.size());
    return pkg;
}

class PackageParserTests: public ::testing::Test {
protected:
    void SetUp() override {
        std::random_device rd;
        m_dir = std::filesystem::temp_directory_path() /
                ("kyty_pkg_test_" + std::to_string(rd()));
        std::filesystem::create_directories(m_dir);
        m_pkg_path = (m_dir / "synthetic.pkg").string();
        m_eboot    = MakeEboot();
        WriteFile(m_pkg_path, MakePkg(MakePfsImage(m_eboot)));
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(m_dir, ec);
    }

    static void WriteFile(const std::string& path, const std::vector<uint8_t>& data) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }

    static std::vector<uint8_t> ReadFile(const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    std::filesystem::path m_dir;
    std::string           m_pkg_path;
    std::vector<uint8_t>  m_eboot;
};

TEST_F(PackageParserTests, ParsesPlainPackage) {
    const auto result = Libs::Firmware::PkgParser::Parse(m_pkg_path);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_FALSE(result.is_encrypted);
    EXPECT_EQ(result.pfs_image_offset, kPkgBodyOffset);
    EXPECT_EQ(result.content_id, "TEST00000-CUSA00000_00-SYNTHETIC0000");
}

TEST_F(PackageParserTests, ExtractsLaunchableGameFolder) {
    const auto result = Libs::Firmware::PkgParser::Parse(m_pkg_path);
    ASSERT_TRUE(result.ok) << result.error;
    ASSERT_FALSE(result.is_encrypted);

    const auto out_dir = (m_dir / "out").string();
    const auto files   = Libs::Firmware::PkgParser::ExtractAll(result, m_pkg_path, out_dir);
    EXPECT_GT(files, 0u);

    // The launcher lists a game only when eboot.bin is present.
    const auto eboot_out = m_dir / "out" / "pfs_files" / "eboot.bin";
    ASSERT_TRUE(std::filesystem::exists(eboot_out));
    EXPECT_EQ(ReadFile(eboot_out), m_eboot);
}

TEST_F(PackageParserTests, RejectsEncryptedBody) {
    std::vector<uint8_t> garbage(4 * kBlockSize);
    std::mt19937         rng(1234);
    for (auto& byte: garbage) {
        byte = static_cast<uint8_t>(rng());
    }
    // Avoid any accidental PFS magic in the noise.
    for (size_t i = 0; i + 4 <= garbage.size(); ++i) {
        if (garbage[i + 8] == 0x0B) {
            garbage[i + 8] = 0;
        }
    }
    const auto pkg_path = (m_dir / "garbage.pkg").string();
    WriteFile(pkg_path, MakePkg(garbage));

    const auto result = Libs::Firmware::PkgParser::Parse(pkg_path);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_TRUE(result.is_encrypted);
    EXPECT_EQ(Libs::Firmware::PkgParser::ExtractAll(result, pkg_path,
                                                    (m_dir / "out2").string()),
              0u);
}

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}

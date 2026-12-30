#include "package/pkgParser.h"
#include "package/pfsParser.h"
#include "common/logging/log.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <optional>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <map>

#if defined(KYTY_HAS_ZLIB)
#include <zlib.h>
#endif

namespace {

uint64_t ReadLe64(const uint8_t* bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= uint64_t(bytes[i]) << (8 * i);
    return value;
}

bool ContainsRange(uint64_t total, uint64_t offset, uint64_t size) {
    return offset <= total && size <= total - offset;
}

bool ReadAt(std::ifstream& file, uint64_t offset, void* data, size_t size) {
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    file.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
    return static_cast<size_t>(file.gcount()) == size;
}

} // namespace

namespace Libs::Firmware {

// ---- Byte-swap helpers (PKG header is big-endian) ----

uint16_t PkgParser::Be16(uint16_t val) {
    return static_cast<uint16_t>((val >> 8) | (val << 8));
}

uint32_t PkgParser::Be32(uint32_t val) {
    return ((val >> 24) & 0x000000FF) |
           ((val >> 8)  & 0x0000FF00) |
           ((val << 8)  & 0x00FF0000) |
           ((val << 24) & 0xFF000000);
}

// ---- Fixed-string reader ----

std::string PkgParser::ReadFixedString(const char* buffer, size_t max_len) {
    std::string str;
    for (size_t i = 0; i < max_len; ++i) {
        if (buffer[i] == '\0') break;
        str += buffer[i];
    }
    return str;
}

// ---- PFS magic check ----

bool PkgParser::HasPfsMagic(const std::vector<uint8_t>& data) {
    if (data.size() < 4) return false;
    // PFS magic: "PFS\0" = 0x50 0x46 0x53 0x00
    return data[0] == 0x50 && data[1] == 0x46 && data[2] == 0x53 && data[3] == 0x00;
}

// ---- Encryption detection ----

bool PkgParser::IsEncrypted(const std::string& pkg_path,
                            uint32_t body_offset,
                            uint64_t body_size,
                            uint64_t* out_pfs_image_offset) {
    if (out_pfs_image_offset) *out_pfs_image_offset = 0;

    // The PFS superblock's 'format' (magic) field lives at superblock offset 0x08
    // (version U64 @ 0x00, format U64 @ 0x08). Its LE32 low word is:
    //   PFS_MAGIC = 20130315 = 0x01332A0B  => bytes 0B 2A 33 01
    //
    // The PFS image is NOT guaranteed to start at body_offset. In retail and fake
    // packages the file-entry/name tables occupy the first body region, and the
    // PFS superblock commonly sits exactly at body_offset + body_size (or later).
    // A blind read at body_offset would return non-PFS bytes and falsely mark a
    // plaintext image "encrypted". We therefore stream from body_offset to EOF
    // and locate the magic with a fixed-size sliding window (constant memory,
    // O(file_size)).
    //
    // A PFSC-compressed PFS has ASCII "PFSC" at its own offset 0x00, which is
    // likewise plaintext and not "encrypted".

    std::ifstream f(pkg_path, std::ios::binary);
    if (!f) return true; // treat unreadable as encrypted

    std::error_code ec;
    const uint64_t total = std::filesystem::file_size(pkg_path, ec);
    if (ec || total == 0) return true;

    const uint64_t start = static_cast<uint64_t>(body_offset);
    const uint64_t end = total; // scan body end and beyond; superblock can sit at body_size boundary
    if (start >= end) return true;

    constexpr size_t kChunk = 1 << 16;           // 64 KiB read
    constexpr size_t kNeedle = 11;               // 11-byte overlap (magic needs 12)
    std::vector<uint8_t> chunk(kChunk);
    std::vector<uint8_t> window;
    window.reserve(kChunk + kNeedle);

    uint64_t abs = start;
    while (abs < end) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(end - abs, kChunk));
        f.seekg(static_cast<std::streamoff>(abs), std::ios::beg);
        f.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(want));
        const size_t got = static_cast<size_t>(f.gcount());
        if (got == 0) break;

        // Rebuild scan window = [tail of previous | fresh chunk]
        window.erase(window.begin(), window.begin() +
                     (window.size() > kNeedle ? window.size() - kNeedle : window.size()));
        const size_t old = window.size();
        window.resize(old + got);
        std::memcpy(window.data() + old, chunk.data(), got);

        // Absolute file offset of window[0..old) is (abs - old) for the tail bytes,
        // but we only need the offset of the magic, which maps to a known position:
        //   a magic at window[k] has absolute offset = (abs - old) + k
        // Because the tail was the last kNeedle bytes ending at 'abs' (start of chunk).
        const uint64_t win_base = abs - old;
        for (size_t k = 0; k + 4 <= window.size(); ++k) {
            const uint64_t off = win_base + k;
            if (off >= 8) {
                const bool is_pfs = (window[k]==0x0B && window[k+1]==0x2A &&
                                     window[k+2]==0x33 && window[k+3]==0x01);
                if (is_pfs) {
                    if (out_pfs_image_offset) *out_pfs_image_offset = off - 8;
                    return false;
                }
            }
            const bool is_pfsc = (window[k]=='P' && window[k+1]=='F' &&
                                  window[k+2]=='S' && window[k+3]=='C');
            if (is_pfsc) {
                if (out_pfs_image_offset) *out_pfs_image_offset = off;
                return false;
            }
        }
        abs += got;
        // Keep the user informed: this scan can cover a whole 200 GB package.
        if ((abs & ((1ull << 30) - 1)) < got) {
            ::printf("KYTY_SCAN_BYTES=%llu\n", static_cast<unsigned long long>(abs));
            ::fflush(stdout);
        }
    }

    return true; // no PFS/compressed magic found
}

// Direct superblock probe at a known candidate offset (much cheaper than a
// whole-package scan when the PFS image sits at its canonical place).
bool TryPfsAt(const std::string& pkg_path, uint64_t offset, uint64_t file_size, uint64_t* out_sb) {
    if (offset == 0 || offset > file_size || file_size - offset < 0x20) return false;
    std::ifstream f(pkg_path, std::ios::binary);
    if (!f) return false;
    uint8_t hdr[0x20] {};
    f.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (static_cast<size_t>(f.gcount()) < sizeof(hdr)) return false;
    uint64_t format = 0;
    std::memcpy(&format, hdr + 8, 8);
    if (format != PFS_FORMAT_MAGIC) return false;
    *out_sb = offset;
    return true;
}

// ---- Header validation ----

bool PkgParser::ValidatePkgHeader(const PkgHeader& hdr, uint64_t file_size) {
    // Magic is stored big-endian in the file; read raw and compare
    const uint32_t raw_magic = hdr.magic; // as read from file (no swap)
    if (raw_magic != PKG_MAGIC) {
        // Also check byte-swapped in case the read was little-endian
        if (Be32(raw_magic) != PKG_MAGIC) {
            return false;
        }
    }

    // Body offset sanity
    const uint32_t body_off = Be32(hdr.body_offset);
    if (body_off != PKG_BODY_OFFSET && body_off != 0) {
        // Some debug PKGs may have different offsets; accept 0x200 or 0
        if (body_off < 0x100 || body_off > file_size) {
            return false;
        }
    }

    // Body size sanity
    const uint32_t body_sz = Be32(hdr.body_size);
    if (body_sz > 0 && body_sz > file_size) {
        return false;
    }

    return true;
}

// ---- PFS superblock encryption check ----
//
// The plaintext-magic heuristic in IsEncrypted() is NOT sufficient: an encrypted
// PFS image still stores its superblock UNENCRYPTED (so the magic at format+0x08
// is present), which made this parser report a retail/fake encrypted package as
// "decrypted" and then extract only garbage. The authoritative signal is the
// PFS_MODE_ENCRYPTED bit in the superblock mode field, so we read that directly.
static bool PfsSuperblockIsEncrypted(const std::string& path, uint64_t pfs_image_offset) {
    if (pfs_image_offset == 0) {
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return false;
    }
    // Layout: version U64 @0x00, format U64 @0x08, flags[4] @0x10, mode U16 @0x1C.
    uint8_t hdr[0x20] = {0};
    f.seekg(static_cast<std::streamoff>(pfs_image_offset), std::ios::beg);
    f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (static_cast<size_t>(f.gcount()) < sizeof(hdr)) {
        return false;
    }
    const uint64_t format = *reinterpret_cast<const uint64_t*>(hdr + 0x08);
    if (format != 20130315ull) { // PFS_FORMAT_MAGIC
        return false;
    }
    const uint16_t mode = *reinterpret_cast<const uint16_t*>(hdr + 0x1C);
    constexpr uint16_t kPfsModeEncrypted = 0x4;
    return (mode & kPfsModeEncrypted) != 0;
}

// ---- Main parse ----

PkgParseResult PkgParser::Parse(const std::string& pkg_path) {
    PkgParseResult result{};
    result.ok = false;
    result.is_encrypted = false;
    result.keys_required_and_missing = false;
    result.file_count = 0;
    result.body_offset = 0;
    result.body_size = 0;

    std::ifstream f(pkg_path, std::ios::binary);
    if (!f) {
        result.error = "Cannot open PKG file: " + pkg_path;
        return result;
    }

    // Read header
    PkgHeader hdr{};
    f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (static_cast<size_t>(f.gcount()) < sizeof(hdr)) {
        result.error = "PKG file too small for header";
        return result;
    }

    const uint64_t file_size = std::filesystem::file_size(pkg_path);

    const auto* header_bytes = reinterpret_cast<const uint8_t*>(&hdr);
    if (std::memcmp(header_bytes, "\x7f" "FIH", 4) == 0) {
        // FIH is little-endian; its embedded CNT remains big-endian. Never
        // treat the superblock location as the base of the PFS block space.
        result.is_finalized_image = true;
        result.pfs_segment_offset = ReadLe64(header_bytes + 0x10);
        result.pfs_segment_size = ReadLe64(header_bytes + 0x18);
        result.pfs_image_offset = ReadLe64(header_bytes + 0x20);
        result.metadata_offset = ReadLe64(header_bytes + 0x58);
        // The embedded CNT body can extend beyond its FIH header-region
        // size. Derive its full extent from the CNT's own 64-bit fields.
        result.metadata_size = 0;
        if (result.pfs_segment_offset < 0x10000 || result.pfs_segment_size < 0x380 ||
            !ContainsRange(file_size, result.pfs_segment_offset, result.pfs_segment_size) ||
            result.metadata_offset < result.pfs_segment_offset + result.pfs_segment_size ||
            !ContainsRange(file_size, result.metadata_offset, sizeof(PkgHeader))) {
            result.error = "Invalid or truncated PS5 FIH segment bounds";
            return result;
        }
        PkgHeader metadata{};
        if (!ReadAt(f, result.metadata_offset, &metadata, sizeof(metadata)) ||
            std::memcmp(&metadata.magic, "\x7f" "CNT", 4) != 0) {
            result.error = "PS5 FIH metadata segment is missing its CNT header";
            return result;
        }
        const auto* cnt_bytes = reinterpret_cast<const uint8_t*>(&metadata);
        uint64_t cnt_body_offset = 0;
        uint64_t cnt_body_size = 0;
        for (unsigned i = 0; i < 8; ++i) {
            cnt_body_offset = (cnt_body_offset << 8) | cnt_bytes[0x20 + i];
            cnt_body_size = (cnt_body_size << 8) | cnt_bytes[0x28 + i];
        }
        const uint64_t cnt_available = file_size - result.metadata_offset;
        if (cnt_body_offset < sizeof(PkgHeader) ||
            !ContainsRange(cnt_available, cnt_body_offset, cnt_body_size)) {
            result.error = "PS5 FIH CNT body lies outside the package";
            return result;
        }
        result.metadata_size = cnt_body_offset + cnt_body_size;
        result.content_id = ReadFixedString(metadata.content_id, sizeof(metadata.content_id));
        result.file_count = Be32(metadata.file_count);
        const uint64_t sb_offset = result.pfs_image_offset == 0 ?
                                   result.pfs_segment_offset : result.pfs_image_offset;
        if (sb_offset < result.pfs_segment_offset ||
            !ContainsRange(result.pfs_segment_size, sb_offset - result.pfs_segment_offset, 0x380)) {
            result.error = "PS5 FIH superblock lies outside the PFS segment";
            return result;
        }
        uint8_t superblock[0x380]{};
        if (!ReadAt(f, sb_offset, superblock, sizeof(superblock)) ||
            ReadLe64(superblock + 8) != PFS_FORMAT_MAGIC) {
            result.error = "PS5 FIH PFS superblock is unreadable or unsupported";
            return result;
        }
        result.pfs_image_offset = sb_offset;
        result.is_plaintext_patched =
            std::memcmp(superblock + 0x370, "PPRPLAIN-NOAUTH!", 16) == 0;
        const uint16_t mode = uint16_t(superblock[0x1c]) | uint16_t(superblock[0x1d]) << 8;
        result.is_encrypted = (mode & PFS_MODE_ENCRYPTED) != 0 && !result.is_plaintext_patched;
        result.keys_required_and_missing = result.is_encrypted;
        if (sb_offset != result.pfs_segment_offset) {
            LOGF("PKG: data-first/NAPS layout (superblock inside segment) - scan extractor will be used");
        }
        result.ok = true;
        return result;
    }

    if (!ValidatePkgHeader(hdr, file_size)) {
        std::ostringstream message;
        message << "Invalid or unsupported PKG header (magic 0x" << std::hex << std::setfill('0');
        for (unsigned i = 0; i < 4; ++i) message << std::setw(2) << unsigned(header_bytes[i]);
        message << ')';
        result.error = message.str();
        return result;
    }

    // Parse fields (big-endian -> host)
    result.content_id = ReadFixedString(hdr.content_id, sizeof(hdr.content_id));
    result.file_count = Be32(hdr.file_count);
    result.body_offset = Be32(hdr.body_offset);
    if (result.body_offset == 0) result.body_offset = PKG_BODY_OFFSET;
    result.body_size = Be32(hdr.body_size);

    LOGF("PKG: content_id='%s', file_count=%u, body_offset=0x%X, body_size=%u",
         result.content_id.c_str(), result.file_count, result.body_offset, result.body_size);

    // Read file table (at table_offset, contains file entries with name + offset + size)
    const uint32_t table_offset = Be32(hdr.table_offset);
    const uint32_t table_entries = Be32(hdr.table_entries);

    // Entry-table sanity: the field is a count of 16-byte PKG file entries and
    // must not imply a table that overruns the file.
    const uint32_t max_header_entries = 4096;
    if (table_offset > 0 && table_offset < file_size && table_entries > 0 &&
        table_entries < max_header_entries) {
        const uint64_t table_bytes =
            static_cast<uint64_t>(table_entries) * PKG_ENTRY_SIZE;
        if (table_bytes <= file_size - table_offset) {
            // The name table pointer is the first u32 of the entry table.
            f.seekg(static_cast<std::streamoff>(table_offset), std::ios::beg);
            uint32_t name_table_off = 0;
            f.read(reinterpret_cast<char*>(&name_table_off), 4);
            name_table_off = Be32(name_table_off);

            if (name_table_off == 0) {
                name_table_off = PKG_NAMETABLE_DEFAULT_OFFSET;
            }

            if (name_table_off > 0 && name_table_off + PKG_NAMETABLE_MAX_READ <= file_size) {
                // Read name table (null-separated names). Bounds are enforced by
                // the +size check above, so a truncated or crafted table cannot
                // drive the seek/read past EOF.
                f.seekg(static_cast<std::streamoff>(name_table_off), std::ios::beg);
                std::vector<char> names(PKG_NAMETABLE_MAX_READ, 0);
                f.read(names.data(), static_cast<std::streamsize>(names.size()));
                const auto got = static_cast<size_t>(f.gcount());

                // Parse null-separated names
                size_t pos = 0;
                while (pos < got) {
                    std::string name;
                    while (pos < got && names[pos] != '\0') {
                        name += names[pos++];
                    }
                    ++pos; // skip null
                    if (!name.empty()) {
                        PkgFileEntry entry;
                        entry.name = name;
                        entry.offset = 0; // exact offsets require full entry table parsing
                        entry.size = 0;
                        result.files.push_back(entry);
                    }
                    if (result.files.size() >= table_entries) break;
                }

                if (result.files.empty()) {
                    LOGF("PKG: name table empty at 0x%X\n", name_table_off);
                }
            } else {
                LOGF("PKG: name table offset 0x%X out of bounds or missing\n", name_table_off);
            }
        } else {
            LOGF("PKG: entry table size %llu exceeds file remainder\n", table_bytes);
        }
    }

    // Detect encryption (check for PFS magic anywhere in the body region).
    result.pfs_image_offset = 0;
    // First check for empty body — an empty body is NOT encrypted, it's just empty
    if (result.body_size == 0) {
        result.is_encrypted = false;
        LOGF("PKG: body is empty (body_size=0) - nothing to extract");
    } else {
        // The PFS image usually sits right after the body, or at its start.
        // Probe those directly before scanning a possibly 200 GB package.
        const uint64_t candidate_offsets[] = {
            static_cast<uint64_t>(result.body_offset) + result.body_size,
            result.body_offset,
        };
        uint64_t sb = 0;
        for (const auto candidate: candidate_offsets) {
            if (TryPfsAt(pkg_path, candidate, file_size, &sb)) {
                result.pfs_image_offset = sb;
                break;
            }
        }
        if (sb != 0) {
            result.is_encrypted = false;
            LOGF("PKG: PFS superblock at candidate offset 0x%llX - no scan needed",
                 static_cast<unsigned long long>(sb));
        } else {
            ::printf("KYTY_SCAN_BYTES=0\n");
            ::fflush(stdout);
            result.is_encrypted = IsEncrypted(pkg_path, result.body_offset,
                                               result.body_size, &result.pfs_image_offset);
        }

        if (!result.is_encrypted) {
            LOGF("PKG: body is decrypted (PFS magic at 0x%llX) - can extract without keys",
                 static_cast<unsigned long long>(result.pfs_image_offset));
        }
        // KytyPlus: the magic heuristic can be fooled (an encrypted PFS keeps a
        // plaintext superblock). The superblock mode bit is authoritative.
        if (PfsSuperblockIsEncrypted(pkg_path, result.pfs_image_offset)) {
            result.is_encrypted = true;
            result.keys_required_and_missing = true;
            LOGF("PKG: PFS superblock mode has the encrypted bit set - decryption required");
        }
        if (result.is_encrypted) {
            LOGF("PKG: body is encrypted - decryption is not supported");
        }
    }

    result.ok = true;
    return result;
}


// ============================================================================
// PS5 data-first / NAPS extraction (generic scan-based PFS reader)
// ============================================================================
// In a data-first (NAPS) package neither the outer nor the inner PFS image has
// its superblock at offset 0; the outer superblock sits near the segment end
// and the inner image (pfs_image.dat) fills the leading blocks. Nothing here
// assumes fixed offsets: the superblock was located during Parse() by a magic
// scan, the root directory block is found by scanning for a "."/".." dirent
// pair, and the inode table is located by cross-validating a block of sane,
// consecutively-numbered inodes whose root inode references that directory
// block. The tree is then walked via direct + indirect block pointers. The
// same routine runs recursively on the extracted inner image.
namespace {

struct ScanInodeInfo {
    uint32_t number = 0;
    uint16_t mode   = 0;
    uint32_t flags  = 0;
    uint64_t size   = 0;
    int64_t  db[12] = {};
    int64_t  ib[5]  = {};
};

struct ScanImage {
    std::ifstream f;
    uint64_t base   = 0;  // absolute file offset of block 0
    uint64_t limit  = 0;  // absolute offset past readable region
    uint64_t sb_abs = 0;  // absolute offset of the superblock
    uint64_t table_start = 0; // absolute offset of the first inode record
    uint32_t version = 0;
    uint32_t mode    = 0;
    uint32_t bsize   = 0;
    uint64_t nblocks = 0;
    uint64_t ninodes = 0;
    int      stride  = 0;  // 0xA8 (D32) or 0x310 (S64), resolved during table scan
    bool     dir_inode_first = true; // dirent field order
    uint32_t root_ino  = 0;
    std::map<uint32_t, uint64_t> inode_abs; // inode number -> absolute file offset
    std::map<uint32_t, ScanInodeInfo> inode_cache; // parsed inodes, shared by passes
    std::map<uint64_t, std::vector<uint8_t>> inode_chunks; // 4 MiB windows of the table
};

bool ScanRead(ScanImage& img, uint64_t abs_off, uint64_t n, uint8_t* out) {
    if (abs_off < img.base || abs_off > img.limit || n > img.limit - abs_off) return false;
    img.f.clear();
    img.f.seekg(static_cast<std::streamoff>(abs_off), std::ios::beg);
    img.f.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
    return static_cast<uint64_t>(img.f.gcount()) == n;
}

// Read [offset, offset + len) from the logical concatenation of a block chain.
bool ChainRead(ScanImage& img, const std::vector<int64_t>& chain, uint64_t offset, uint64_t len,
               uint8_t* out) {
    if (img.bsize == 0) return false;
    while (len > 0) {
        const uint64_t block_index = offset / img.bsize;
        const uint64_t in_block    = offset % img.bsize;
        if (block_index >= chain.size()) return false;
        const uint64_t take = std::min<uint64_t>(len, img.bsize - in_block);
        const uint64_t abs  = img.base + static_cast<uint64_t>(chain[block_index]) * img.bsize + in_block;
        if (!ScanRead(img, abs, take, out)) return false;
        out += take;
        offset += take;
        len -= take;
    }
    return true;
}

#if defined(KYTY_HAS_ZLIB)
// Inflate one PFSC block, trying the zlib wrapper then raw deflate.
bool InflateBlock(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
    for (const int wbits: {15, -15}) {
        z_stream zs {};
        zs.next_in   = const_cast<Bytef*>(src);
        zs.avail_in  = static_cast<uInt>(src_len);
        zs.next_out  = dst;
        zs.avail_out = static_cast<uInt>(dst_len);
        if (inflateInit2(&zs, wbits) != Z_OK) {
            return false;
        }
        const int  rc = inflate(&zs, Z_FINISH);
        const uInt left = zs.avail_out;
        inflateEnd(&zs);
        if (rc == Z_STREAM_END && left == 0) {
            return true;
        }
    }
    return false;
}
#endif

// Bound on inode bookkeeping so a package with millions of files cannot
// exhaust memory; lookups still work once the cache stops growing.
constexpr size_t kInodeCacheLimit = 1u << 20;

ScanInodeInfo ScanParseRec(const uint8_t* rec, int stride) {
    ScanInodeInfo ino{};
    std::memcpy(&ino.number, rec + 0x00, 4);
    std::memcpy(&ino.mode,   rec + 0x04, 2);
    std::memcpy(&ino.flags,  rec + 0x10, 4);
    if (stride == 0x310) {
        std::memcpy(&ino.size, rec + 0x18, 8);
        for (int i = 0; i < 12; ++i) std::memcpy(&ino.db[i], rec + 0x30 + i * 8, 8);
        for (int i = 0; i < 5;  ++i) std::memcpy(&ino.ib[i], rec + 0x90 + i * 8, 8);
    } else {
        uint32_t sz32 = 0; std::memcpy(&sz32, rec + 0x18, 4);
        ino.size = sz32;
        int32_t v = 0;
        for (int i = 0; i < 12; ++i) { std::memcpy(&v, rec + 0x20 + i * 4, 4); ino.db[i] = v; }
        for (int i = 0; i < 5;  ++i) { std::memcpy(&v, rec + 0x50 + i * 4, 4); ino.ib[i] = v; }
    }
    return ino;
}

bool ScanInodeSane(const ScanImage& img, const ScanInodeInfo& ino) {
    const uint16_t m = ino.mode;
    const bool kind_ok = (m & 0xF000) == INODE_MODE_DIR || (m & 0xF000) == INODE_MODE_FILE || m == 2 || m == 3;
    if (!kind_ok) return false;
    if (ino.number == 0 || ino.number > 65535) return false;
    if (img.ninodes && ino.number > img.ninodes * 4) return false;
    if (((ino.mode & 0xF000) == INODE_MODE_FILE || ino.mode == 2) && ino.size > static_cast<uint64_t>(img.limit - img.base)) return false;
    int ptrs = 0;
    for (int i = 0; i < 12; ++i) {
        if (ino.db[i] <= 0) break;
        if (static_cast<uint64_t>(ino.db[i]) >= img.nblocks) return false;
        ++ptrs;
    }
    // A sane inode in a real table almost always references >= 1 data block.
    if (ptrs == 0) {
        for (int i = 0; i < 5; ++i) {
            if (ino.ib[i] <= 0) break;
            if (static_cast<uint64_t>(ino.ib[i]) >= img.nblocks) return false;
            ++ptrs;
        }
    }
    return ptrs > 0;
}

// Try to parse "." then ".." at block start with a given field order.
bool ScanProbeRootDir(const uint8_t* blk, size_t blen, bool inode_first, uint32_t* root_ino) {
    if (blen < 48) return false;
    const size_t ino_off  = inode_first ? 0 : 4;
    const size_t type_off = inode_first ? 4 : 0;
    uint32_t ino0 = 0; std::memcpy(&ino0,  blk + ino_off,  4);
    uint32_t typ0 = 0; std::memcpy(&typ0,  blk + type_off, 4);
    uint32_t ns0  = 0; std::memcpy(&ns0,   blk + 8,  4);
    if (typ0 != DIRENT_TYPE_DOT || ns0 == 0 || ns0 > 8 || ino0 == 0) return false;
    if (blk[16] != static_cast<uint8_t>('.')) return false;
    const size_t e2 = 16 + ((static_cast<size_t>(ns0) + 7) & ~static_cast<size_t>(7));
    if (e2 + 17 > blen) return false;
    uint32_t typ1 = 0; std::memcpy(&typ1, blk + e2 + type_off, 4);
    uint32_t ns1  = 0; std::memcpy(&ns1,  blk + e2 + 8, 4);
    if (typ1 != DIRENT_TYPE_DOTDOT || ns1 > 8) return false;
    if (blk[e2 + 16] != static_cast<uint8_t>('.') || blk[e2 + 17] != static_cast<uint8_t>('.')) return false;
    if (root_ino) *root_ino = ino0;
    return true;
}

// Parse a whole directory block into (name, inode) pairs (no recursion).
bool ScanReadDir(const uint8_t* blk, size_t blen, bool inode_first,
                 std::vector<std::pair<std::string, uint32_t>>& out) {
    out.clear();
    size_t pos = 0;
    const size_t ino_off  = inode_first ? 0 : 4;
    const size_t type_off = inode_first ? 4 : 0;
    while (pos + 17 <= blen) {
        uint32_t ino = 0, typ = 0, ns = 0;
        std::memcpy(&ino, blk + pos + ino_off,  4);
        std::memcpy(&typ, blk + pos + type_off, 4);
        std::memcpy(&ns,  blk + pos + 8,        4);
        if (typ == 0 || typ > DIRENT_TYPE_DOTDOT) break;
        if (ns == 0 || ns > 255 || pos + 16 + ns > blen) break;
        std::string name(reinterpret_cast<const char*>(blk + pos + 16));
        if (typ == DIRENT_TYPE_DOT || typ == DIRENT_TYPE_DOTDOT) {
            pos += 16 + ((static_cast<size_t>(ns) + 7) & ~static_cast<size_t>(7));
            continue;
        }
        if (ino == 0) break;
        out.emplace_back(name, ino);
        pos += 16 + ((static_cast<size_t>(ns) + 7) & ~static_cast<size_t>(7));
        if (out.size() > 65536) break;
    }
    return !out.empty();
}

std::vector<int64_t> ScanChain(ScanImage& img, const ScanInodeInfo& ino) {
    std::vector<int64_t> out;
    for (int i = 0; i < 12; ++i) {
        if (ino.db[i] <= 0) break;
        if (static_cast<uint64_t>(ino.db[i]) >= img.nblocks) break;
        out.push_back(ino.db[i]);
    }
    const size_t pw = (img.stride == 0x310) ? 8 : 4;
    const size_t per = img.bsize / pw;
    std::vector<uint8_t> blk(img.bsize);
    for (int lvl = 0; lvl < 5; ++lvl) {
        if (ino.ib[lvl] <= 0) break;
        if (static_cast<uint64_t>(ino.ib[lvl]) >= img.nblocks) break;
        if (!ScanRead(img, img.base + static_cast<uint64_t>(ino.ib[lvl]) * img.bsize, img.bsize, blk.data())) break;
        for (size_t j = 0; j < per; ++j) {
            if (pw == 8) {
                if (j * 8 + 8 > img.bsize) break;
                int64_t p = 0; std::memcpy(&p, blk.data() + j * 8, 8);
                if (p <= 0 || static_cast<uint64_t>(p) >= img.nblocks) goto next_level;
                out.push_back(p);
            } else {
                if (j * 4 + 4 > img.bsize) break;
                int32_t p = 0; std::memcpy(&p, blk.data() + j * 4, 4);
                if (p <= 0 || static_cast<uint64_t>(p) >= img.nblocks) goto next_level;
                out.push_back(p);
            }
        }
        next_level:;
    }
    return out;
}

bool ScanRootRefsBlock(ScanImage& img, const ScanInodeInfo& root, uint64_t dir_blk) {
    auto chain = ScanChain(img, root);
    for (int64_t b : chain) if (static_cast<uint64_t>(b) == dir_blk) return true;
    return false;
}

// Fast path: the superblock already names the root inode and bounds the inode
// table. Look only there instead of reading the whole segment block by block
// (a full scan reads tens of percent of a large package with tiny reads).
// Validates the candidate root inode against its first directory block.
bool ScanLocateTableKnown(ScanImage& img, uint32_t root_inode, uint64_t inode_blocks) {
    if (root_inode == 0) return false;
    uint64_t max_b = img.nblocks - 1;
    if (inode_blocks > 0) {
        max_b = std::min<uint64_t>(max_b, inode_blocks + 2);
    } else {
        max_b = std::min<uint64_t>(max_b, 8);
    }
    const size_t read_len = 32 * 0x310;
    std::vector<uint8_t> buf(read_len);
    std::vector<uint8_t> dir_blk(img.bsize);
    for (int s = 0; s < 2; ++s) {
        const int stride = s == 0 ? 0x310 : 0xA8;
        for (uint64_t b = 1; b <= max_b; ++b) {
            const uint64_t off = img.base + b * img.bsize;
            if (!ScanRead(img, off, read_len, buf.data())) continue;
            std::map<uint32_t, uint64_t> cand;
            int run = 0;
            for (size_t k = 0; k * stride + stride <= read_len && run < 64; ++k) {
                ScanInodeInfo ino = ScanParseRec(buf.data() + k * stride, stride);
                if (!ScanInodeSane(img, ino)) break;
                cand[ino.number] = off + k * stride;
                ++run;
            }
            auto root_it = cand.find(root_inode);
            if (root_it == cand.end()) continue;
            uint8_t rec[0x310];
            if (!ScanRead(img, root_it->second, stride, rec)) continue;
            ScanInodeInfo root = ScanParseRec(rec, stride);
            if ((root.mode & 0xF000) != INODE_MODE_DIR) continue;
            // The root inode must point at a block starting with "." / "..".
            int64_t first = 0;
            for (int i = 0; i < 12; ++i) {
                if (root.db[i] > 0) { first = root.db[i]; break; }
            }
            if (first <= 0 || static_cast<uint64_t>(first) >= img.nblocks) continue;
            if (!ScanRead(img, img.base + static_cast<uint64_t>(first) * img.bsize, img.bsize,
                          dir_blk.data())) continue;
            bool order = false;
            uint32_t rino = 0;
            for (int o = 0; o < 2 && rino == 0; ++o) {
                const bool inode_first = (o == 0);
                if (ScanProbeRootDir(dir_blk.data(), 64, inode_first, &rino)) order = inode_first;
            }
            if (rino == 0) continue;
            img.stride = stride;
            img.table_start = off;
            img.dir_inode_first = order;
            img.root_ino = root_inode;
            img.inode_abs.clear();
            for (const auto& kv : cand) img.inode_abs[kv.first] = kv.second;
            LOGF("PKG: scan-image inode table block %llu stride=0x%X (%u inodes, known geometry)",
                 static_cast<unsigned long long>(b), stride, run);
            return true;
        }
    }
    return false;
}


// Step B: locate the inode table (cross-checked vs root dir block). The range
// is read sequentially in multi-megabyte chunks (HDD friendly) and both inode
// strides are tried over the same data.
bool ScanLocateTableRange(ScanImage& img, uint64_t lo, uint64_t hi) {
    const uint64_t dir_blk = img.inode_abs.count(0) ? img.inode_abs[0] : UINT64_MAX;
    hi = std::min<uint64_t>(hi, img.nblocks - 1);
    if (lo > hi) return false;
    const uint64_t chunk_blocks = std::max<uint64_t>(1, (8u << 20) / img.bsize);
    std::vector<uint8_t> buf;
    std::vector<uint8_t> dir_blk_scratch(img.bsize);
    for (uint64_t b0 = lo; b0 <= hi; b0 += chunk_blocks) {
        const uint64_t count = std::min<uint64_t>(chunk_blocks, hi - b0 + 1);
        buf.resize(static_cast<size_t>(count * img.bsize));
        if (!ScanRead(img, img.base + b0 * img.bsize, buf.size(), buf.data())) continue;
        if ((b0 & 0xFFFu) == 0) {
            ::printf("KYTY_SCAN_BYTES=%llu\n",
                     static_cast<unsigned long long>((b0 - lo) * img.bsize));
            ::fflush(stdout);
        }
        for (int s = 0; s < 2; ++s) {
            const int stride = s == 0 ? 0x310 : 0xA8;
            for (uint64_t bb = 0; bb < count; ++bb) {
                const uint8_t* block = buf.data() + bb * img.bsize;
                const uint64_t off   = img.base + (b0 + bb) * img.bsize;
                std::map<uint32_t, uint64_t> cand;
                int run = 0;
                for (size_t k = 0; k * stride + stride <= img.bsize && run < 64; ++k) {
                    ScanInodeInfo ino = ScanParseRec(block + k * stride, stride);
                    if (!ScanInodeSane(img, ino)) break;
                    cand[ino.number] = off + k * stride;
                    ++run;
                }
                if (run < 3) continue;
                // Cross-check every candidate: when the root directory block is
                // known, the root inode must reference it; otherwise validate a
                // directory inode by the "." / ".." entries in its first data block.
                for (const auto& kv : cand) {
                    uint8_t rec[0x310];
                    if (!ScanRead(img, kv.second, stride, rec)) continue;
                    ScanInodeInfo ino = ScanParseRec(rec, stride);
                    if ((ino.mode & 0xF000) != INODE_MODE_DIR && ino.mode != 3) continue;
                    bool matched = false;
                    if (dir_blk != UINT64_MAX) {
                        matched = ScanRootRefsBlock(img, ino, dir_blk);
                    } else {
                        int64_t first = 0;
                        for (int i = 0; i < 12; ++i) {
                            if (ino.db[i] > 0) { first = ino.db[i]; break; }
                        }
                        bool order = false;
                        uint32_t rino = 0;
                        if (first > 0 && static_cast<uint64_t>(first) < img.nblocks &&
                            ScanRead(img, img.base + static_cast<uint64_t>(first) * img.bsize,
                                     img.bsize, dir_blk_scratch.data())) {
                            for (int o = 0; o < 2 && rino == 0; ++o) {
                                const bool inode_first = (o == 0);
                                if (ScanProbeRootDir(dir_blk_scratch.data(), 64, inode_first, &rino)) {
                                    order = inode_first;
                                }
                            }
                        }
                        if (rino != 0) {
                            img.dir_inode_first = order;
                            img.root_ino = rino;
                            matched = true;
                        }
                    }
                    if (matched) {
                        img.stride = stride;
                        img.table_start = off;
                        img.inode_abs.clear();
                        if (dir_blk != UINT64_MAX) img.inode_abs[0] = dir_blk; // keep dir block cache
                        for (const auto& kv2 : cand) img.inode_abs[kv2.first] = kv2.second;
                        LOGF("PKG: scan-image inode table block %llu stride=0x%X (%u inodes)",
                             static_cast<unsigned long long>(b0 + bb), stride, run);
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

// Locate the inode table, trying the most likely regions first: the blocks
// around the superblock (data-first images keep metadata near it), then the
// start of the block space, and only then the whole segment.
bool ScanLocateTable(ScanImage& img) {
    const uint64_t sb_blk =
        (img.sb_abs >= img.base && img.bsize != 0) ? (img.sb_abs - img.base) / img.bsize : 0;
    constexpr uint64_t kWindow = 1024; // ~64 MB around the superblock
    if (ScanLocateTableRange(img, sb_blk > kWindow ? sb_blk - kWindow : 0, sb_blk + kWindow)) {
        return true;
    }
    if (ScanLocateTableRange(img, 0, 4096)) {
        return true;
    }
    return ScanLocateTableRange(img, 0, UINT64_MAX);
}

// Persist/restore the discovered metadata so a retried install skips the scan.
void ScanSaveCache(const std::string& out_dir, const std::string& pkg_path,
                   const ScanImage& img) {
    std::error_code size_ec;
    const auto size = std::filesystem::file_size(pkg_path, size_ec);
    if (size_ec) return;
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    std::ofstream out(std::filesystem::path(out_dir) / "_kyty_scan_cache.txt", std::ios::trunc);
    if (!out) return;
    out << "pkg=" << pkg_path << "\n"
        << "size=" << size << "\n"
        << "table_start=" << img.table_start << "\n"
        << "stride=" << img.stride << "\n"
        << "root=" << img.root_ino << "\n"
        << "order=" << (img.dir_inode_first ? 1 : 0) << "\n";
}

bool ScanLoadCache(const std::string& out_dir, const std::string& pkg_path, ScanImage& img) {
    std::ifstream in(std::filesystem::path(out_dir) / "_kyty_scan_cache.txt");
    if (!in) return false;
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    std::error_code size_ec;
    const auto size = std::filesystem::file_size(pkg_path, size_ec);
    if (size_ec || kv["pkg"] != pkg_path || kv["size"] != std::to_string(size)) return false;
    try {
        img.table_start = std::stoull(kv["table_start"]);
        img.stride = std::stoi(kv["stride"]);
        img.root_ino = static_cast<uint32_t>(std::stoul(kv["root"]));
        img.dir_inode_first = kv["order"] == "1";
    } catch (...) {
        return false;
    }
    if (img.table_start == 0 || img.stride == 0 || img.root_ino == 0) return false;
    LOGF("PKG: reusing cached scan metadata (table=0x%llX stride=0x%X root=0x%X)",
         static_cast<unsigned long long>(img.table_start), img.stride, img.root_ino);
    return true;
}

// Read one inode record through 4 MiB windows of the inode table. Per-record
// reads are ~0.5 ms on an HDD each; windowed reads make a full walk sequential.
bool ScanReadInodeRecord(ScanImage& img, uint32_t num, std::vector<uint8_t>& rec) {
    constexpr uint64_t kChunkBytes = 4u << 20;
    const uint64_t entries_per_chunk =
        std::max<uint64_t>(1, kChunkBytes / static_cast<uint64_t>(img.stride));
    const uint64_t chunk_index = (num - 1) / entries_per_chunk;
    const uint64_t chunk_off   = img.table_start + chunk_index * entries_per_chunk * img.stride;

    auto it = img.inode_chunks.find(chunk_index);
    if (it == img.inode_chunks.end()) {
        if (img.inode_chunks.size() >= 4) {
            img.inode_chunks.erase(img.inode_chunks.begin());
        }
        const uint64_t want = std::min<uint64_t>(entries_per_chunk * img.stride,
                                                img.limit > chunk_off ? img.limit - chunk_off : 0);
        if (want < img.stride) {
            return false;
        }
        std::vector<uint8_t> chunk(static_cast<size_t>(want));
        if (!ScanRead(img, chunk_off, want, chunk.data())) {
            return false;
        }
        it = img.inode_chunks.emplace(chunk_index, std::move(chunk)).first;
    }

    const uint64_t in_chunk = (num - 1) % entries_per_chunk;
    const size_t   offset   = static_cast<size_t>(in_chunk) * img.stride;
    if (offset + img.stride > it->second.size()) {
        return false;
    }
    rec.assign(it->second.begin() + static_cast<std::ptrdiff_t>(offset),
               it->second.begin() + static_cast<std::ptrdiff_t>(offset + img.stride));
    return true;
}

bool ScanGetInode(ScanImage& img, uint32_t num, ScanInodeInfo& out) {
    auto cached = img.inode_cache.find(num);
    if (cached != img.inode_cache.end()) {
        out = cached->second;
        return true;
    }
    auto it = img.inode_abs.find(num);
    if (it != img.inode_abs.end()) {
        std::vector<uint8_t> rec(img.stride);
        if (!ScanRead(img, it->second, img.stride, rec.data())) return false;
        out = ScanParseRec(rec.data(), img.stride);
        if (img.inode_cache.size() < kInodeCacheLimit) {
            img.inode_cache[num] = out;
        }
        return true;
    }
    // Dense-table fallback: record N-1 of the table is inode N when the table is
    // packed consecutively. Validate the record's own number before trusting it.
    if (img.stride != 0 && img.table_start != 0 && num >= 1) {
        std::vector<uint8_t> rec;
        if (ScanReadInodeRecord(img, num, rec)) {
            auto ino = ScanParseRec(rec.data(), img.stride);
            if (ino.number == num && ScanInodeSane(img, ino)) {
                if (img.inode_abs.size() < kInodeCacheLimit) {
                    img.inode_abs[num] = img.table_start + static_cast<uint64_t>(num - 1) * img.stride;
                }
                if (img.inode_cache.size() < kInodeCacheLimit) {
                    img.inode_cache[num] = ino;
                }
                out = ino;
                return true;
            }
        }
    }
    return false;
}

uint64_t ScanWriteFile(ScanImage& img, const ScanInodeInfo& ino, const std::string& out_path) {
    // PFSC-compressed inode: its data blocks form one compressed stream.
    // Decode block by block straight to disk; holding the whole stream (up to
    // tens of GB on a real game) in memory would not fit a 16 GB machine.
    if ((ino.flags & INODE_FLAG_COMPRESSED) != 0) {
        auto chain = ScanChain(img, ino);
        uint8_t hdr[PFSC_HEADER_SIZE] = {};
        if (chain.empty() || !ChainRead(img, chain, 0, sizeof(hdr), hdr)) return 0;
        if (hdr[0] != 'P' || hdr[1] != 'F' || hdr[2] != 'S' || hdr[3] != 'C') return 0;
        uint32_t block_count = 0;
        uint64_t logical     = 0;
        std::memcpy(&block_count, hdr + 0x0C, 4);
        std::memcpy(&logical, hdr + 0x10, 8);
        const uint64_t max_blocks =
            (logical + PFSC_LOGICAL_BLOCK_SIZE - 1) / PFSC_LOGICAL_BLOCK_SIZE;
        if (block_count == 0 || block_count != max_blocks || block_count > (1u << 26)) return 0;
        const size_t table_len = (static_cast<size_t>(block_count) + 1) * PFSC_OFFSET_ENTRY_SIZE;
        if (table_len > (128u << 20)) return 0;
        std::vector<uint8_t> table(table_len);
        if (!ChainRead(img, chain, PFSC_BLOCK_OFFSETS_OFFSET, table_len, table.data())) return 0;

        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) return 0;
        std::vector<uint8_t> comp;
        std::vector<uint8_t> raw(PFSC_LOGICAL_BLOCK_SIZE);
        uint64_t written = 0;
        for (uint32_t i = 0; i < block_count; ++i) {
            uint64_t cur = 0, next = 0;
            std::memcpy(&cur, table.data() + static_cast<size_t>(i) * 8, 8);
            std::memcpy(&next, table.data() + (static_cast<size_t>(i) + 1) * 8, 8);
            if (next < cur || next > ino.size * 2 + table_len + (1ull << 40)) break;
            const size_t comp_len = static_cast<size_t>(next - cur);
            const uint64_t base   = static_cast<uint64_t>(i) * PFSC_LOGICAL_BLOCK_SIZE;
            const size_t raw_len  = (base + PFSC_LOGICAL_BLOCK_SIZE <= logical)
                                        ? PFSC_LOGICAL_BLOCK_SIZE
                                        : static_cast<size_t>(logical - base);
            if (comp_len == 0 || raw_len == 0) break;
            comp.resize(comp_len);
            if (!ChainRead(img, chain, cur, comp_len, comp.data())) break;
            if (comp_len == raw_len) {
                // Stored uncompressed.
                out.write(reinterpret_cast<const char*>(comp.data()),
                          static_cast<std::streamsize>(comp_len));
            } else {
#if defined(KYTY_HAS_ZLIB)
                if (!InflateBlock(comp.data(), comp_len, raw.data(), raw_len)) break;
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw_len));
#else
                break;
#endif
            }
            written += raw_len;
        }
        out.close();
        return written;
    }

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return 0;
    auto chain = ScanChain(img, ino);
    uint64_t remaining = ino.size;
    uint64_t written = 0;
    // Coalesce runs of consecutive blocks into multi-megabyte reads; per-block
    // 64 KiB reads leave an HDD seeking instead of streaming.
    constexpr uint64_t kChunk = 4 << 20;
    std::vector<uint8_t> buf;
    size_t i = 0;
    while (i < chain.size() && remaining > 0) {
        size_t j = i + 1;
        while (j < chain.size() && chain[j] == chain[j - 1] + 1) {
            ++j;
        }
        uint64_t run_bytes = std::min<uint64_t>((j - i) * img.bsize, remaining);
        uint64_t run_off = img.base + static_cast<uint64_t>(chain[i]) * img.bsize;
        while (run_bytes > 0) {
            const size_t take = static_cast<size_t>(std::min<uint64_t>(run_bytes, kChunk));
            buf.resize(take);
            if (!ScanRead(img, run_off, take, buf.data())) {
                out.close();
                return written;
            }
            out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(take));
            run_off += take;
            run_bytes -= take;
            written += take;
        }
        remaining -= std::min<uint64_t>((j - i) * img.bsize, remaining);
        i = j;
    }
    out.close();
    return written;
}

bool ScanSafeName(const std::string& n) {
    if (n.empty() || n == "." || n == "..") return false;
    for (char c : n) if (c == '\\' || c == ':') return false;
    if (n.front() == '/') return false;
    return true;
}

struct ScanProgress {
    uint32_t done  = 0;
    uint32_t total = 0;
    uint64_t bytes_done  = 0;
    uint64_t bytes_total = 0;
};

uint32_t ScanWalk(ScanImage& img, uint32_t dir_ino, const std::string& prefix,
                  const std::string& out_dir, int depth, ScanProgress* progress = nullptr) {
    if (depth > 16) return 0;
    ScanInodeInfo dino{};
    if (!ScanGetInode(img, dir_ino, dino)) return 0;
    auto chain = ScanChain(img, dino);
    std::vector<uint8_t> blk(img.bsize);
    uint32_t count = 0;
    for (int64_t b : chain) {
        if (!ScanRead(img, img.base + static_cast<uint64_t>(b) * img.bsize, img.bsize, blk.data())) break;
        std::vector<std::pair<std::string, uint32_t>> entries;
        if (!ScanReadDir(blk.data(), img.bsize, img.dir_inode_first, entries)) continue;
        for (const auto& e : entries) {
            if (!ScanSafeName(e.first)) continue;
            ScanInodeInfo cino{};
            if (!ScanGetInode(img, e.second, cino)) continue;
            const std::string rel = prefix.empty() ? e.first : prefix + "/" + e.first;
            const std::filesystem::path dst = std::filesystem::path(out_dir) / rel;
            if ((cino.mode & 0xF000) == INODE_MODE_DIR) {
                std::error_code ec2;
                std::filesystem::create_directories(dst, ec2);
                count += ScanWalk(img, e.second, rel, out_dir, depth + 1, progress);
            } else if ((cino.mode & 0xF000) == INODE_MODE_FILE) {
                std::error_code ec2;
                std::filesystem::create_directories(dst.parent_path(), ec2);
                const uint64_t written = ScanWriteFile(img, cino, dst.string());
                if (written > 0) {
                    ++count;
                    LOGF("PKG:  extracted %s (%llu bytes)", rel.c_str(),
                         static_cast<unsigned long long>(written));
                } else {
                    LOGF("PKG:  failed to write %s", rel.c_str());
                }
                if (progress != nullptr) {
                    ++progress->done;
                    progress->bytes_done += written;
                    ::printf("\nKYTY_PROGRESS=%llu/%llu\n",
                             static_cast<unsigned long long>(progress->bytes_done),
                             static_cast<unsigned long long>(progress->bytes_total));
                    ::printf("KYTY_FILES=%u/%u\n", progress->done, progress->total);
                    ::fflush(stdout);
                }
            }
        }
    }
    return count;
}

// Count the files (and their logical bytes) a ScanWalk over this tree would
// write, for progress totals.
void ScanCountFiles(ScanImage& img, uint32_t dir_ino, int depth, ScanProgress& progress) {
    if (depth > 16) return;
    ScanInodeInfo dino{};
    if (!ScanGetInode(img, dir_ino, dino)) return;
    auto chain = ScanChain(img, dino);
    std::vector<uint8_t> blk(img.bsize);
    for (int64_t b : chain) {
        if (!ScanRead(img, img.base + static_cast<uint64_t>(b) * img.bsize, img.bsize, blk.data())) break;
        std::vector<std::pair<std::string, uint32_t>> entries;
        if (!ScanReadDir(blk.data(), img.bsize, img.dir_inode_first, entries)) continue;
        for (const auto& e : entries) {
            if (!ScanSafeName(e.first)) continue;
            ScanInodeInfo cino{};
            if (!ScanGetInode(img, e.second, cino)) continue;
            if ((cino.mode & 0xF000) == INODE_MODE_DIR) {
                ScanCountFiles(img, e.second, depth + 1, progress);
            } else if ((cino.mode & 0xF000) == INODE_MODE_FILE) {
                ++progress.total;
                progress.bytes_total += cino.size;
            }
        }
    }
}

// Extract a whole tree with KYTY_PROGRESS lines the launcher turns into a
// determinate progress bar.
uint32_t ScanExtractTree(ScanImage& img, uint32_t root_ino, const std::string& out_dir) {
    ::printf("\nKYTY_STAGE=scanning\n");
    ::fflush(stdout);
    ScanProgress progress;
    ScanCountFiles(img, root_ino, 0, progress);
    ::printf("KYTY_STAGE=extracting\n");
    ::printf("KYTY_PROGRESS=0/%llu\n", static_cast<unsigned long long>(progress.bytes_total));
    ::printf("KYTY_FILES=0/%u\n", progress.total);
    ::fflush(stdout);
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    return ScanWalk(img, root_ino, "", out_dir, 0, &progress);
}

// Walk an image whose superblock is at sb_abs inside [base, limit). Extracts
// the whole file tree to out_dir. Returns files written.
uint32_t ScanExtractImage(const std::string& pkg_path, uint64_t base, uint64_t limit,
                          uint64_t sb_abs, const std::string& out_dir) {
    ScanImage img;
    img.base  = base;
    img.limit = limit;
    img.sb_abs = sb_abs;
    img.f.open(pkg_path, std::ios::binary);
    if (!img.f) return 0;

    uint8_t sb[0x380];
    if (!ScanRead(img, sb_abs, sizeof(sb), sb)) return 0;
    if (ReadLe64(sb + 8) != PFS_FORMAT_MAGIC) return 0;
    img.version = static_cast<uint32_t>(ReadLe64(sb));
    img.mode    = static_cast<uint32_t>(sb[0x1C] | (sb[0x1D] << 8));
    img.bsize   = static_cast<uint32_t>(ReadLe64(sb + 0x20));
    img.nblocks = ReadLe64(sb + 0x28);
    img.nblocks = std::max(img.nblocks, ReadLe64(sb + 0x38)); // real span is in num_data_blocks
    img.ninodes = ReadLe64(sb + 0x30);
    if (img.bsize == 0 || img.bsize > 0x100000) return 0;
    if (img.nblocks == 0 || img.nblocks * img.bsize > (img.limit - img.base) * 2) {
        // tolerate over-reported geometry by clamping to readable blocks
        const uint64_t readable = (img.limit - img.base) / img.bsize;
        if (readable == 0) return 0;
        img.nblocks = std::max(img.nblocks, readable);
    }
    LOGF("PKG: scan-image base=0x%llX sb=0x%llX v=%u mode=0x%X bs=%u blocks=%llu",
         static_cast<unsigned long long>(img.base), static_cast<unsigned long long>(img.sb_abs),
         img.version, img.mode, img.bsize, static_cast<unsigned long long>(img.nblocks));

    if (!ScanLocateTableKnown(img, static_cast<uint32_t>(ReadLe64(sb + 0x48)), ReadLe64(sb + 0x40))) {
        if (!ScanLocateTable(img)) { LOGF("PKG: scan-image: inode table not found"); return 0; }
    }

    return ScanExtractTree(img, img.root_ino, out_dir);
}

// Scan a region for the PFS superblock magic; returns UINT64_MAX when none.
// Probes the tail and the head first: in data-first images the metadata sits
// near the end, and reading a 200 GB segment from the front is pointless then.
uint64_t ScanFindSuperblock(ScanImage& img_unused, const std::string& path,
                            uint64_t abs_base, uint64_t abs_limit) {
    (void)img_unused;
    if (abs_limit <= abs_base) return UINT64_MAX;
    std::ifstream sf(path, std::ios::binary);
    if (!sf) return UINT64_MAX;
    const size_t chunk = 8 << 20;
    std::vector<uint8_t> buf(chunk + 16);
    const auto scan_range = [&](uint64_t from, uint64_t to) -> uint64_t {
        uint64_t pos = from;
        while (pos < to) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(to - pos, chunk));
            sf.clear();
            sf.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
            sf.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(want));
            const size_t got = static_cast<size_t>(sf.gcount());
            if (got < 16) return UINT64_MAX;
            for (size_t i = 0; i + 16 <= got; ++i) {
                if (buf[i + 8] == 0x0B && buf[i + 9] == 0x2A && buf[i + 10] == 0x33 &&
                    buf[i + 11] == 0x01) {
                    const uint64_t v = ReadLe64(buf.data() + i);
                    if (v == 1 || v == 2 || v == 3) return pos + i;
                }
            }
            pos += got - 15;
        }
        return UINT64_MAX;
    };

    const uint64_t tail_window = std::min<uint64_t>(abs_limit - abs_base, 512ull << 20);
    if (auto hit = scan_range(abs_limit - tail_window, abs_limit); hit != UINT64_MAX) return hit;
    const uint64_t head_window = std::min<uint64_t>(abs_limit - abs_base, 64ull << 20);
    if (auto hit = scan_range(abs_base, abs_base + head_window); hit != UINT64_MAX) return hit;

    ::printf("KYTY_SCAN_BYTES=0\n");
    ::fflush(stdout);
    return scan_range(abs_base, abs_limit);
}

} // namespace


// Content-carving fallback used when the NAPS outer PFS table cannot be decoded.
// Finds the game payload directly by content signatures inside the segment:
//   eboot.bin   - first/best 64-bit ELF (span computed from program headers)
//   param.json  - { ... "contentId"/"titleId" ... } JSON blob
//   icon0.png   - PNG (carved to its IEND terminator)
// Produces a minimal, runnable game folder so the install actually succeeds.
namespace {

uint64_t CarveCopy(std::ifstream& f, uint64_t abs_off, uint64_t n, const std::string& out_path) {
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return 0;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(out_path).parent_path(), ec);
    std::vector<uint8_t> buf(1 << 20);
    uint64_t remain = n, total = 0;
    while (remain > 0) {
        const size_t take = static_cast<size_t>(std::min<uint64_t>(remain, buf.size()));
        f.clear();
        f.seekg(static_cast<std::streamoff>(abs_off + total), std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(take));
        const size_t got = static_cast<size_t>(f.gcount());
        if (!got) break;
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(got));
        remain -= got; total += got;
    }
    out.close();
    return total;
}

// Exact byte span of a 64-bit ELF starting at hdr (>= 64 bytes read).
uint64_t ElfSpan(const uint8_t* h, size_t have) {
    if (have < 0x40) return 0;
    if (!(h[0]==0x7F && h[1]==0x45 && h[2]==0x4C && h[3]==0x46)) return 0;
    if (h[4] != 2) return 0; // 64-bit only (PS5)
    uint64_t phoff = 0; std::memcpy(&phoff, h + 0x20, 8);
    uint16_t phentsize = 0; std::memcpy(&phentsize, h + 0x36, 2);
    uint16_t phnum = 0;     std::memcpy(&phnum,     h + 0x38, 2);
    if (phoff == 0 || phoff > 0x100000 || phentsize < 0x38 || phnum == 0 || phnum > 0x400) return 0;
    if (phoff + static_cast<uint64_t>(phentsize) * phnum > 0x400000) return 0;
    return phoff + static_cast<uint64_t>(phentsize) * phnum; // header part; data extent computed below
}

// Full extent including program-header payloads. Reads program headers from file.
uint64_t ElfFullSpan(std::ifstream& f, uint64_t abs_off, const uint8_t* hdr) {
    uint64_t phoff = 0; std::memcpy(&phoff, hdr + 0x20, 8);
    uint16_t phentsize = 0; std::memcpy(&phentsize, hdr + 0x36, 2);
    uint16_t phnum = 0; std::memcpy(&phnum, hdr + 0x38, 2);
    uint64_t header_end = phoff + static_cast<uint64_t>(phentsize) * phnum;
    uint64_t extent = header_end;
    std::vector<uint8_t> phbuf(static_cast<size_t>(header_end - phoff));
    f.clear();
    f.seekg(static_cast<std::streamoff>(abs_off + phoff), std::ios::beg);
    f.read(reinterpret_cast<char*>(phbuf.data()), static_cast<std::streamsize>(phbuf.size()));
    if (static_cast<size_t>(f.gcount()) < phbuf.size()) return header_end;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = phbuf.data() + i * phentsize;
        uint64_t p_offset = 0, p_filesz = 0;
        std::memcpy(&p_offset, ph + 0x08, 8);
        std::memcpy(&p_filesz, ph + 0x20, 8);
        if (p_filesz > 0 && p_offset + p_filesz > extent && p_offset < (1ull << 40))
            extent = p_offset + p_filesz;
    }
    return extent;
}

// True when the ELF's PT_DYNAMIC holds a standard dynamic array with the
// strtab/symtab entries the linker needs (a linkable image, not a post-load
// dump whose dynamic area was reused for relocations).
bool ElfDynamicLooksValid(std::ifstream& f, uint64_t abs_off, const uint8_t* hdr) {
    uint64_t phoff = 0; std::memcpy(&phoff, hdr + 0x20, 8);
    uint16_t phentsize = 0; std::memcpy(&phentsize, hdr + 0x36, 2);
    uint16_t phnum = 0;     std::memcpy(&phnum,     hdr + 0x38, 2);
    if (phoff == 0 || phentsize < 0x38 || phnum == 0) return false;
    std::vector<uint8_t> phbuf(static_cast<size_t>(phentsize) * phnum);
    f.clear();
    f.seekg(static_cast<std::streamoff>(abs_off + phoff), std::ios::beg);
    f.read(reinterpret_cast<char*>(phbuf.data()), static_cast<std::streamsize>(phbuf.size()));
    if (static_cast<size_t>(f.gcount()) < phbuf.size()) return false;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint8_t* ph = phbuf.data() + i * phentsize;
        uint32_t p_type = 0; std::memcpy(&p_type, ph, 4);
        if (p_type != 2) continue; // PT_DYNAMIC
        uint64_t p_offset = 0, p_filesz = 0;
        std::memcpy(&p_offset, ph + 0x08, 8);
        std::memcpy(&p_filesz, ph + 0x20, 8);
        if (p_filesz < 16 || p_filesz > 0x10000) return false;
        std::vector<uint8_t> dyn(static_cast<size_t>(p_filesz));
        f.clear();
        f.seekg(static_cast<std::streamoff>(abs_off + p_offset), std::ios::beg);
        f.read(reinterpret_cast<char*>(dyn.data()), static_cast<std::streamsize>(dyn.size()));
        if (static_cast<size_t>(f.gcount()) < dyn.size()) return false;
        bool has_strtab = false, has_symtab = false;
        for (size_t o = 0; o + 16 <= dyn.size(); o += 16) {
            int64_t tag = 0; uint64_t val = 0;
            std::memcpy(&tag, dyn.data() + o, 8);
            std::memcpy(&val, dyn.data() + o + 8, 8);
            if (tag == 0) break;
            if (tag == 5 && val != 0) has_strtab = true;  // DT_STRTAB
            if (tag == 6 && val != 0) has_symtab = true;  // DT_SYMTAB
        }
        return has_strtab && has_symtab;
    }
    return false;
}

uint32_t ScanCarveGame(const std::string& pkg_path, uint64_t seg_base, uint64_t seg_end,
                       const std::string& output_dir) {
    std::ifstream f(pkg_path, std::ios::binary);
    if (!f) return 0;
    const uint64_t kChunk = 16 << 20;
    std::vector<uint8_t> buf(static_cast<size_t>(kChunk) + 64);
    uint64_t pos = seg_base;

    uint64_t elf_off = UINT64_MAX, elf_span = 0;
    bool     elf_valid = false;
    uint64_t json_off = UINT64_MAX, json_len = 0;
    uint64_t png_off = UINT64_MAX, png_end = UINT64_MAX;

    while (pos < seg_end) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(seg_end - pos, kChunk));
        f.clear();
        f.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(want + 64));
        const size_t got = static_cast<size_t>(f.gcount());
        if (got < 16) break;
        for (size_t i = 0; i + 16 <= got; ++i) {
            // ELF (a package can hold several; a linkable one with a real
            // dynamic array beats a larger post-load dump)
            if (buf[i]==0x7F && buf[i+1]==0x45 && buf[i+2]==0x4C && buf[i+3]==0x46 && buf[i+4]==0x02) {
                const uint64_t hdr_span = ElfSpan(buf.data() + i, got - i);
                const uint64_t span = hdr_span > 0 ? ElfFullSpan(f, pos + i, buf.data() + i) : 0;
                if (span >= 0x10000 && span < (1ull << 34)) {
                    const bool valid_dyn = ElfDynamicLooksValid(f, pos + i, buf.data() + i);
                    LOGF("PKG: ELF candidate @0x%llX span=0x%llX dynamic=%s",
                         static_cast<unsigned long long>(pos + i),
                         static_cast<unsigned long long>(span), valid_dyn ? "valid" : "unusable");
                    if ((valid_dyn && !elf_valid) || (valid_dyn == elf_valid && span > elf_span)) {
                        elf_off   = pos + i;
                        elf_span  = span;
                        elf_valid = valid_dyn;
                    }
                }
            }
            // param.json: '{' ... "contentId"/"titleId" nearby
            if (json_off == UINT64_MAX && buf[i] == static_cast<uint8_t>('{')) {
                for (size_t j = i + 1; j + 10 <= got && j < i + 4096; ++j) {
                    if (buf[j] == static_cast<uint8_t>('"')) {
                        const bool content = got - j >= 10 &&
                                             std::memcmp(buf.data() + j, "\"contentId\"", 10) == 0;
                        const bool title = got - j >= 9 &&
                                           std::memcmp(buf.data() + j, "\"titleId\"", 9) == 0;
                        if (content || title) {
                            // find matching close brace (naive depth count, json here is flat/small)
                            int depth = 0; size_t end = 0;
                            for (size_t k = i; k < got && k < i + 0x2000; ++k) {
                                if (buf[k] == '{') ++depth;
                                else if (buf[k] == '}') { if (--depth == 0) { end = k + 1; break; } }
                            }
                            if (end > i) { json_off = pos + i; json_len = end - i; }
                            break;
                        }
                    }
                }
            }
            // PNG: carve from signature to IEND
            if (png_off == UINT64_MAX &&
                buf[i]==0x89 && buf[i+1]==0x50 && buf[i+2]==0x4E && buf[i+3]==0x47 &&
                buf[i+4]==0x0D && buf[i+5]==0x0A && buf[i+6]==0x1A && buf[i+7]==0x0A) {
                png_off = pos + i;
                // IEND marker: 49 45 4E 44 AE 42 60 82
                for (size_t j = i + 8; j + 8 <= got && j < i + 0x10000; ++j) {
                    if (buf[j]==0x49 && buf[j+1]==0x45 && buf[j+2]==0x4E && buf[j+3]==0x44 &&
                        buf[j+4]==0xAE && buf[j+5]==0x42 && buf[j+6]==0x60 && buf[j+7]==0x82) {
                        png_end = pos + j + 8; break;
                    }
                }
                if (png_end == UINT64_MAX) png_off = UINT64_MAX; // incomplete -> treat as none
            }
            if (json_off != UINT64_MAX && png_off != UINT64_MAX) { /* keep scanning for a larger ELF */ }
        }
        pos += got > 64 ? got - 64 : got;
    }

    uint32_t n = 0;
    const std::filesystem::path root = std::filesystem::path(output_dir) / "pfs_files";
    std::error_code ec;
    std::filesystem::create_directories(root / "sce_sys", ec);

    if (elf_off != UINT64_MAX) {
        uint8_t hdr[0x40];
        f.clear();
        f.seekg(static_cast<std::streamoff>(elf_off), std::ios::beg);
        f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        const uint64_t full = ElfFullSpan(f, elf_off, hdr);
        const uint64_t capped = std::min<uint64_t>(full, 512ull << 20);
        if (CarveCopy(f, elf_off, capped, (root / "eboot.bin").string()) == capped) { ++n; LOGF("PKG: carved eboot.bin (%llu bytes @0x%llX, dynamic %s)", (unsigned long long)capped, (unsigned long long)elf_off, elf_valid ? "valid" : "unusable"); }
    }
    if (json_off != UINT64_MAX && json_len > 0 && json_len < (1 << 20)) {
        if (CarveCopy(f, json_off, json_len, (root / "sce_sys" / "param.json").string()) == json_len) { ++n; LOGF("PKG: carved sce_sys/param.json (%llu bytes)", (unsigned long long)json_len); }
    }
    if (png_off != UINT64_MAX && png_end > png_off && png_end - png_off < (64ull << 20)) {
        if (CarveCopy(f, png_off, png_end - png_off, (root / "sce_sys" / "icon0.png").string()) == png_end - png_off) { ++n; LOGF("PKG: carved sce_sys/icon0.png (%llu bytes)", (unsigned long long)(png_end - png_off)); }
    }
    LOGF("PKG: carve fallback extracted %u file(s)", n);
    return n;
}

} // namespace


uint32_t PkgParser::ExtractDataFirst(const std::string& pkg_path,
                                      uint64_t pfs_segment_offset,
                                      uint64_t pfs_segment_size,
                                      uint64_t superblock_offset,
                                      const std::string& output_dir) {
    LOGF("PKG: data-first extraction (seg=0x%llX+%llu, sb=0x%llX)",
         static_cast<unsigned long long>(pfs_segment_offset),
         static_cast<unsigned long long>(pfs_segment_size),
         static_cast<unsigned long long>(superblock_offset));

    const uint64_t seg_end = pfs_segment_offset + pfs_segment_size;
    std::error_code fsec;
    const uint64_t carve_end = std::max(pfs_segment_offset + pfs_segment_size, static_cast<uint64_t>(std::filesystem::file_size(pkg_path, fsec)));

    // ---- outer walk: find pfs_image.dat blocks without writing intermediate copies ----
    ScanImage outer;
    outer.base  = pfs_segment_offset;
    outer.limit = seg_end;
    outer.sb_abs = superblock_offset;
    outer.f.open(pkg_path, std::ios::binary);
    if (!outer.f) { LOGF("PKG: cannot open %s", pkg_path.c_str()); return 0; }

    uint32_t outer_root_inode   = 0;
    uint64_t outer_inode_blocks = 0;
    {
        uint8_t sb[0x380];
        if (!ScanRead(outer, superblock_offset, sizeof(sb), sb)) return 0;
        if (ReadLe64(sb + 8) != PFS_FORMAT_MAGIC) return 0;
        outer.version = static_cast<uint32_t>(ReadLe64(sb));
        outer.mode    = static_cast<uint32_t>(sb[0x1C] | (sb[0x1D] << 8));
        outer.bsize   = static_cast<uint32_t>(ReadLe64(sb + 0x20));
        outer.nblocks = ReadLe64(sb + 0x28);
        outer.nblocks = std::max(outer.nblocks, ReadLe64(sb + 0x38));
        outer.ninodes = ReadLe64(sb + 0x30);
        outer_root_inode   = static_cast<uint32_t>(ReadLe64(sb + 0x48));
        outer_inode_blocks = ReadLe64(sb + 0x40);
        if (outer.bsize == 0 || outer.bsize > 0x100000) return 0;
        const uint64_t readable = pfs_segment_size / outer.bsize;
        if (outer.nblocks == 0 || outer.nblocks > readable) outer.nblocks = readable;
        if (outer.nblocks == 0) return 0;
        const bool plain = std::memcmp(sb + 0x370, "PPRPLAIN-NOAUTH!", 16) == 0;
        if ((outer.mode & PFS_MODE_ENCRYPTED) != 0 && !plain) {
            LOGF("PKG: outer PFS encrypted and not plaintext-patched");
            return 0;
        }
    }

    const bool carve_only = std::getenv("KYTY_PKG_CARVE_ONLY") != nullptr;
    if (!carve_only && !ScanLoadCache(output_dir, pkg_path, outer)) {
        if (!ScanLocateTableKnown(outer, outer_root_inode, outer_inode_blocks)) {
            if (!ScanLocateTable(outer)) { LOGF("PKG: outer inode table not found - carving content"); return ScanCarveGame(pkg_path, pfs_segment_offset, carve_end, output_dir); }
        }
        ScanSaveCache(output_dir, pkg_path, outer);
    }
    if (carve_only) {
        LOGF("PKG: carve-only requested - extracting by content signatures");
        return ScanCarveGame(pkg_path, pfs_segment_offset, carve_end, output_dir);
    }
    if (std::getenv("KYTY_PKG_SCAN_ONLY") != nullptr) {
        // Validation mode: stop once the metadata location is known and cached.
        return 1;
    }
    // Read the outer root directory and find pfs_image.dat.
    ScanInodeInfo root{};
    if (!ScanGetInode(outer, outer.root_ino, root)) return 0;
    auto rchain = ScanChain(outer, root);
    std::vector<uint8_t> blk(outer.bsize);
    std::vector<std::pair<std::string, uint32_t>> entries;
    for (int64_t b : rchain) {
        if (!ScanRead(outer, outer.base + static_cast<uint64_t>(b) * outer.bsize, outer.bsize, blk.data())) break;
        std::vector<std::pair<std::string, uint32_t>> part;
        if (ScanReadDir(blk.data(), outer.bsize, outer.dir_inode_first, part)) {
            entries.insert(entries.end(), part.begin(), part.end());
        }
    }
    if (entries.empty()) { LOGF("PKG: outer root directory is unreadable"); return 0; }

    uint32_t pfs_image_ino = 0;
    for (const auto& e : entries) {
        LOGF("PKG: outer entry: %s (inode %u)", e.first.c_str(), e.second);
        if (e.first == "pfs_image.dat") pfs_image_ino = e.second;
    }
    if (pfs_image_ino == 0) {
        // No inner image: treat the outer tree as the game tree itself.
        LOGF("PKG: no pfs_image.dat; extracting outer tree directly");
        const std::string out = (std::filesystem::path(output_dir) / "pfs_files").string();
        std::error_code ec2;
        std::filesystem::create_directories(out, ec2);
        return ScanExtractTree(outer, outer.root_ino, out);
    }

    ScanInodeInfo inner_file{};
    if (!ScanGetInode(outer, pfs_image_ino, inner_file)) return 0;
    auto ichain = ScanChain(outer, inner_file);
    if (ichain.empty()) { LOGF("PKG: pfs_image.dat has no data blocks"); return 0; }

    // If the chain is contiguous, parse the inner image in place (no 1GB spill).
    bool contiguous = true;
    for (size_t i = 1; i < ichain.size(); ++i) {
        if (ichain[i] != ichain[i - 1] + 1) { contiguous = false; break; }
    }

    uint64_t inner_base = 0, inner_limit = 0;
    std::string spill_path;
    if (contiguous) {
        inner_base  = outer.base + static_cast<uint64_t>(ichain.front()) * outer.bsize;
        inner_limit = inner_base + inner_file.size * (inner_file.size >= outer.bsize ? 1 : 1);
        inner_limit = inner_base + inner_file.size;
    } else {
        spill_path = (std::filesystem::path(output_dir) / "_naps_inner.pfs").string();
        std::error_code ec2;
        std::filesystem::create_directories(output_dir, ec2);
        std::ofstream out(spill_path, std::ios::binary | std::ios::trunc);
        if (!out) return 0;
        std::vector<uint8_t> copybuf(outer.bsize);
        uint64_t remain = inner_file.size;
        for (int64_t b : ichain) {
            const uint64_t off = outer.base + static_cast<uint64_t>(b) * outer.bsize;
            const uint64_t take = std::min<uint64_t>(outer.bsize, remain);
            if (!ScanRead(outer, off, take, copybuf.data())) break;
            out.write(reinterpret_cast<const char*>(copybuf.data()), static_cast<std::streamsize>(take));
            remain -= take;
        }
        out.close();
        if (remain > 0) { LOGF("PKG: pfs_image.dat spill truncated"); return 0; }
        inner_base = 0;
        inner_limit = inner_file.size;
        LOGF("PKG: spilled inner image to %s (%llu bytes)", spill_path.c_str(),
             static_cast<unsigned long long>(inner_file.size));
    }

    // Find the inner superblock (it may sit anywhere, including near the end).
    ScanImage dummy{};
    const uint64_t inner_sb = ScanFindSuperblock(dummy, contiguous ? pkg_path : spill_path,
                                                 inner_base, inner_limit);
    if (inner_sb == UINT64_MAX) {
        LOGF("PKG: inner image has no PFS superblock - carving content");
        return ScanCarveGame(pkg_path, pfs_segment_offset, carve_end, output_dir);
    }
    LOGF("PKG: inner superblock at 0x%llX", static_cast<unsigned long long>(inner_sb));

    const std::string out = (std::filesystem::path(output_dir) / "pfs_files").string();
    std::error_code ec3;
    std::filesystem::create_directories(out, ec3);

    // Recursive reuse: parse the inner image with the same scanner.
    const std::string& inner_path = contiguous ? pkg_path : spill_path;
    const uint32_t n = ScanExtractImage(inner_path, inner_base, inner_limit, inner_sb, out);

    if (!spill_path.empty() && n > 0) {
        std::error_code ec4;
        std::filesystem::remove(spill_path, ec4);
    }
    LOGF("PKG: data-first extraction complete, %u file(s) to %s", n, out.c_str());
    if (n == 0) return ScanCarveGame(pkg_path, pfs_segment_offset, carve_end, output_dir);
    return n;
}


// ============================================================================
// PS5 finalized-image (FIH) NAPS extraction: outer signed PFS ->
// naps_pkg_layout.dat block map -> pfs_image.dat (stored/Kraken 256 KiB
// blocks) -> inner flat PFS tree. Used for plaintext-patched (PPRPLAIN)
// packages whose layout the generic scanner cannot decode.
// ============================================================================
namespace {

uint16_t NapsLe16(const uint8_t* b, size_t o) { uint16_t v = 0; std::memcpy(&v, b + o, 2); return v; }
uint32_t NapsLe32(const uint8_t* b, size_t o) { uint32_t v = 0; std::memcpy(&v, b + o, 4); return v; }
uint64_t NapsLe64(const uint8_t* b, size_t o) { return ReadLe64(b + o); }
uint32_t NapsBe32(const uint8_t* b, size_t o) {
	return (uint32_t{b[o]} << 24) | (uint32_t{b[o + 1]} << 16) | (uint32_t{b[o + 2]} << 8) | uint32_t{b[o + 3]};
}
uint64_t NapsBe64(const uint8_t* b, size_t o) {
	uint64_t v = 0;
	for (int i = 0; i < 8; ++i) v = (v << 8) | b[o + i];
	return v;
}
uint8_t NapsAtByte(const uint8_t* b, size_t len, size_t i) { return i < len ? b[i] : 0; }
uint32_t NapsReadLe32Bounded(const uint8_t* b, size_t len, size_t o) {
	uint32_t v = 0;
	for (int i = 0; i < 4; ++i) v |= uint32_t{NapsAtByte(b, len, o + i)} << (8 * i);
	return v;
}
uint64_t NapsReadLe64Bounded(const uint8_t* b, size_t len, size_t o) {
	uint64_t v = 0;
	for (int i = 0; i < 8; ++i) v |= uint64_t{NapsAtByte(b, len, o + i)} << (8 * i);
	return v;
}
void NapsWriteLe32Bounded(uint8_t* b, size_t len, size_t o, uint32_t v) {
	for (int i = 0; i < 4; ++i) {
		if (o + i < len) b[o + i] = static_cast<uint8_t>(v >> (8 * i));
	}
}
void NapsWriteLe64Bounded(uint8_t* b, size_t len, size_t o, uint64_t v) {
	for (int i = 0; i < 8; ++i) {
		if (o + i < len) b[o + i] = static_cast<uint8_t>(v >> (8 * i));
	}
}
uint32_t NapsBswap32(uint32_t v) {
	return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}
uint64_t NapsBswap64(uint64_t v) {
	uint64_t r = 0;
	for (int i = 0; i < 8; ++i) r |= ((v >> (8 * i)) & 0xFFu) << (8 * (7 - i));
	return r;
}
uint32_t NapsShl32(uint32_t v, int32_t n) { return (n >= 0 && n < 32) ? static_cast<uint32_t>(v << n) : 0; }
uint32_t NapsShr32(uint32_t v, int32_t n) { return (n >= 0 && n < 32) ? static_cast<uint32_t>(v >> n) : 0; }
uint32_t NapsRotl32(uint32_t v, uint32_t n) {
	n &= 31;
	return n ? static_cast<uint32_t>((v << n) | (v >> (32 - n))) : v;
}
uint32_t NapsClz32(uint32_t v) {
	if (v == 0) return 32;
	uint32_t n = 0;
	while ((v & 0x80000000u) == 0) { v <<= 1; ++n; }
	return n;
}
uint32_t NapsBsr32(uint32_t v) { return v == 0 ? 0 : 31 - NapsClz32(v); }
uint32_t NapsBsf32(uint32_t v) {
	if (v == 0) return 0;
	uint32_t n = 0;
	while ((v & 1u) == 0) { v >>= 1; ++n; }
	return n;
}
uint32_t NapsReverse11(uint32_t v) {
	uint32_t r = 0;
	for (int i = 0; i < 11; ++i) { r = (r << 1) | (v & 1u); v >>= 1; }
	return r;
}

// ---- Kraken (Oodle newLZ) block decoder for headerless PS5 blocks ----

enum class KrakenStatus { Ok, Malformed, Unsupported };


constexpr size_t kKrakenChunkMax = 0x20000;
constexpr size_t kKrakenSeedSize = 8;
constexpr uint32_t kKrakenChunk0SubLit = 0x01;
constexpr uint32_t kKrakenChunk0NewLz = 0x02;
constexpr uint32_t kKrakenChunk1SubLit = 0x10;
constexpr uint32_t kKrakenChunk1NewLz = 0x20;
constexpr uint32_t kKrakenChunk1Restart = 0x40;
constexpr uint32_t kKrakenCodePrefixOrg[12] = {0x0, 0x0, 0x2, 0x6, 0xE, 0x1E, 0x3E, 0x7E, 0xFE, 0x1FE, 0x2FE, 0x3FE};

struct KrakenBitReader {
	const uint8_t* b = nullptr;
	size_t len = 0;
	size_t p = 0;
	size_t bound = 0;
	uint32_t bits = 0;
	int32_t bit_pos = 24;
	bool bwd = false;

	void RefillF() {
		while (bit_pos > 0) {
			uint32_t byte = p < bound ? NapsAtByte(b, len, p) : 0;
			bits |= NapsShl32(byte, bit_pos);
			bit_pos -= 8;
			++p;
		}
	}
	void RefillB() {
		while (bit_pos > 0) {
			--p;
			uint32_t byte = p < len && p >= bound ? NapsAtByte(b, len, p) : 0;
			bits |= NapsShl32(byte, bit_pos);
			bit_pos -= 8;
		}
	}
	void Refill() { bwd ? RefillB() : RefillF(); }
	static KrakenBitReader Forward(const uint8_t* src, size_t src_len, size_t start, size_t end) {
		KrakenBitReader r;
		r.b = src; r.len = src_len; r.p = start; r.bound = end;
		r.RefillF();
		return r;
	}
	static KrakenBitReader Backward(const uint8_t* src, size_t src_len, size_t low, size_t high) {
		KrakenBitReader r;
		r.b = src; r.len = src_len; r.p = high; r.bound = low; r.bwd = true;
		r.RefillB();
		return r;
	}
	uint32_t ReadBitNoRefill() {
		uint32_t r = bits >> 31;
		bits <<= 1;
		++bit_pos;
		return r;
	}
	uint32_t ReadBit() { Refill(); return ReadBitNoRefill(); }
	uint32_t ReadBitsNoRefill(uint32_t n) {
		uint32_t r = NapsShr32(bits, 32 - static_cast<int32_t>(n));
		bits = NapsShl32(bits, static_cast<int32_t>(n));
		bit_pos += static_cast<int32_t>(n);
		return r;
	}
	uint32_t ReadBitsNoRefillZero(uint32_t n) {
		uint32_t r = NapsShr32(bits >> 1, 31 - static_cast<int32_t>(n));
		bits = NapsShl32(bits, static_cast<int32_t>(n));
		bit_pos += static_cast<int32_t>(n);
		return r;
	}
	int32_t ReadFluff(int32_t num_symbols) {
		if (num_symbols == 256) return 0;
		int32_t x = std::min(257 - num_symbols, num_symbols) * 2;
		uint32_t y = NapsBsr32(static_cast<uint32_t>(x - 1)) + 1;
		uint32_t v = NapsShr32(bits, 32 - static_cast<int32_t>(y));
		uint32_t z = (1u << y) - static_cast<uint32_t>(x);
		if ((v >> 1) >= z) {
			bits = NapsShl32(bits, static_cast<int32_t>(y));
			bit_pos += static_cast<int32_t>(y);
			return static_cast<int32_t>(v - z);
		}
		bits = NapsShl32(bits, static_cast<int32_t>(y) - 1);
		bit_pos += static_cast<int32_t>(y) - 1;
		return static_cast<int32_t>(v >> 1);
	}
	uint32_t ReadMoreThan24(uint32_t n) {
		uint32_t rv = 0;
		if (n <= 24) {
			rv = ReadBitsNoRefillZero(n);
		} else {
			uint32_t hi = ReadBitsNoRefill(24) << (n - 24);
			Refill();
			rv = hi + ReadBitsNoRefill(n - 24);
		}
		Refill();
		return rv;
	}
	uint32_t ReadDistance(uint8_t v8) {
		uint32_t v = v8;
		uint32_t rv = 0;
		if (v < 0xF0) {
			uint32_t n = (v >> 4) + 4;
			uint32_t w = NapsRotl32(bits | 1u, n);
			bit_pos += static_cast<int32_t>(n);
			uint32_t m = (2u << n) - 1;
			bits = w & ~m;
			rv = (((w & m) << 4) + (v & 0xFu)) - 248u;
		} else {
			uint32_t n = v - 0xF0 + 4;
			uint32_t w = NapsRotl32(bits | 1u, n);
			bit_pos += static_cast<int32_t>(n);
			uint32_t m = (2u << n) - 1;
			bits = w & ~m;
			uint32_t r = 8322816u + ((w & m) << 12);
			Refill();
			r += bits >> 20;
			bit_pos += 12;
			bits <<= 12;
			rv = r;
		}
		Refill();
		return rv;
	}
	bool ReadLength(uint32_t& out_v) {
		int32_t n = 31 - static_cast<int32_t>(NapsBsr32(bits));
		if (n > 12) return false;
		bit_pos += n;
		bits = NapsShl32(bits, n);
		Refill();
		n += 7;
		bit_pos += n;
		out_v = NapsShr32(bits, 32 - n) - 64u;
		bits = NapsShl32(bits, n);
		Refill();
		return true;
	}
};

struct KrakenHuffLut {
	uint8_t bits2len[2064]{};
	uint8_t bits2sym[2064]{};
};

bool KrakenDecodeBytesCore(const uint8_t* src, size_t src_len, uint8_t* out, size_t out_off, size_t out_end,
		size_t src_off, size_t src_end0, size_t src_mid_org, const KrakenHuffLut& lut) {
	int64_t src_i = static_cast<int64_t>(src_off);
	int64_t src_mid = static_cast<int64_t>(src_mid_org);
	int64_t src_end = static_cast<int64_t>(src_end0);
	uint32_t src_bits = 0, src_mid_bits = 0, src_end_bits = 0;
	int32_t src_bitpos = 0, src_mid_bitpos = 0, src_end_bitpos = 0;
	size_t dst = out_off;
	if (src_i > src_mid || src_mid > src_end || src_end > static_cast<int64_t>(src_len)) return false;
	while (dst < out_end) {
		int64_t bp = static_cast<int64_t>(static_cast<uint32_t>(src_bitpos) & 31u);
		if (src_mid - src_i <= 1) {
			if (src_mid - src_i == 1) src_bits |= NapsShl32(NapsAtByte(src, src_len, static_cast<size_t>(src_i)), static_cast<int32_t>(bp));
		} else {
			src_bits |= NapsShl32(uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_i))} |
				(uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_i + 1))} << 8), static_cast<int32_t>(bp));
		}
		size_t k = src_bits & 0x7FFu;
		int32_t n = lut.bits2len[k];
		src_bitpos -= n;
		src_bits = NapsShr32(src_bits, n);
		out[dst++] = lut.bits2sym[k];
		src_i += (7 - src_bitpos) >> 3;
		src_bitpos &= 7;
		if (dst < out_end) {
			int64_t ebp = static_cast<int64_t>(static_cast<uint32_t>(src_end_bitpos) & 31u);
			int64_t mbp = static_cast<int64_t>(static_cast<uint32_t>(src_mid_bitpos) & 31u);
			if (src_end - src_mid <= 1) {
				if (src_end - src_mid == 1) {
					uint32_t byte = NapsAtByte(src, src_len, static_cast<size_t>(src_mid));
					src_end_bits |= NapsShl32(byte, static_cast<int32_t>(ebp));
					src_mid_bits |= NapsShl32(byte, static_cast<int32_t>(mbp));
				}
			} else {
				uint32_t vv = uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_end - 2))} |
					(uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_end - 1))} << 8);
				src_end_bits |= NapsShl32(((vv >> 8) | (vv << 8)) & 0xFFFFu, static_cast<int32_t>(ebp));
				src_mid_bits |= NapsShl32(uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_mid))} |
					(uint32_t{NapsAtByte(src, src_len, static_cast<size_t>(src_mid + 1))} << 8), static_cast<int32_t>(mbp));
			}
			k = src_end_bits & 0x7FFu;
			n = lut.bits2len[k];
			out[dst++] = lut.bits2sym[k];
			src_end_bitpos -= n;
			src_end_bits = NapsShr32(src_end_bits, n);
			src_end -= (7 - src_end_bitpos) >> 3;
			src_end_bitpos &= 7;
			if (dst < out_end) {
				k = src_mid_bits & 0x7FFu;
				n = lut.bits2len[k];
				out[dst++] = lut.bits2sym[k];
				src_mid_bitpos -= n;
				src_mid_bits = NapsShr32(src_mid_bits, n);
				src_mid += (7 - src_mid_bitpos) >> 3;
				src_mid_bitpos &= 7;
			}
		}
		if (src_i > src_mid || src_mid > src_end) return false;
	}
	return src_i == static_cast<int64_t>(src_mid_org) && src_end == src_mid;
}

bool KrakenHuffMakeLut(const uint32_t prefix_cur[12], KrakenHuffLut& lut, const uint8_t syms[1280]) {
	size_t currslot = 0;
	for (size_t i = 1; i < 11; ++i) {
		size_t start = kKrakenCodePrefixOrg[i];
		size_t count = prefix_cur[i] - kKrakenCodePrefixOrg[i];
		if (count != 0) {
			size_t stepsize = size_t{1} << (11 - i);
			size_t num_to_set = count << (11 - i);
			if (currslot + num_to_set > 2048) return false;
			for (size_t j = currslot; j < currslot + num_to_set; ++j) lut.bits2len[j] = static_cast<uint8_t>(i);
			size_t p = currslot;
			for (size_t j = 0; j < count; ++j) {
				for (size_t q = p; q < p + stepsize; ++q) lut.bits2sym[q] = syms[start + j];
				p += stepsize;
			}
			currslot += num_to_set;
		}
	}
	size_t num_to_set = prefix_cur[11] - kKrakenCodePrefixOrg[11];
	if (num_to_set != 0) {
		if (currslot + num_to_set > 2048) return false;
		size_t start = kKrakenCodePrefixOrg[11];
		for (size_t j = currslot; j < currslot + num_to_set; ++j) lut.bits2len[j] = 11;
		for (size_t j = 0; j < num_to_set; ++j) lut.bits2sym[currslot + j] = syms[start + j];
		currslot += num_to_set;
	}
	return currslot == 2048;
}

int32_t KrakenHuffReadOld(KrakenBitReader& bits, uint8_t syms[1280], uint32_t code_prefix[12]) {
	if (bits.ReadBitNoRefill() != 0) {
		int32_t sym = 0;
		int32_t num_symbols = 0;
		int32_t avg = 32;
		int32_t forced = static_cast<int32_t>(bits.ReadBitsNoRefill(2));
		uint32_t thres = 1u << (31 - (20u >> forced));
		bool skip = bits.ReadBit() != 0;
		while (true) {
			if (!skip) {
				if ((bits.bits & 0xFF000000u) == 0) return -1;
				sym += static_cast<int32_t>(bits.ReadBitsNoRefill(2 * (NapsClz32(bits.bits) + 1))) - 2 + 1;
				if (sym >= 256) break;
			}
			skip = false;
			bits.Refill();
			if ((bits.bits & 0xFF000000u) == 0) return -1;
			int32_t n = static_cast<int32_t>(bits.ReadBitsNoRefill(2 * (NapsClz32(bits.bits) + 1))) - 2 + 1;
			if (sym + n > 256) return -1;
			bits.Refill();
			num_symbols += n;
			while (n != 0) {
				n -= 1;
				if (bits.bits < thres) return -1;
				uint32_t lz = NapsClz32(bits.bits);
				uint32_t v = bits.ReadBitsNoRefill(lz + static_cast<uint32_t>(forced) + 1);
				int32_t vv = static_cast<int32_t>(v) + ((static_cast<int32_t>(lz) - 1) << forced);
				int32_t codelen = (-(vv & 1) ^ (vv >> 1)) + ((avg + 2) >> 2);
				if (codelen < 1 || codelen > 11) return -1;
				avg = codelen + ((3 * avg + 2) >> 2);
				bits.Refill();
				uint32_t cp = code_prefix[codelen];
				code_prefix[codelen] = cp + 1;
				if (cp >= 1280) return -1;
				syms[cp] = static_cast<uint8_t>(sym);
				sym += 1;
			}
			if (sym == 256) break;
		}
		return (sym == 256 && num_symbols >= 2) ? num_symbols : -1;
	}
	int32_t num_symbols = static_cast<int32_t>(bits.ReadBitsNoRefill(8));
	if (num_symbols == 0) return -1;
	if (num_symbols == 1) {
		syms[0] = static_cast<uint8_t>(bits.ReadBitsNoRefill(8));
	} else {
		uint32_t codelen_bits = bits.ReadBitsNoRefill(3);
		if (codelen_bits > 4) return -1;
		for (int32_t i = 0; i < num_symbols; ++i) {
			bits.Refill();
			uint32_t sym = bits.ReadBitsNoRefill(8);
			uint32_t codelen = bits.ReadBitsNoRefillZero(codelen_bits) + 1;
			if (codelen > 11) return -1;
			uint32_t cp = code_prefix[codelen];
			code_prefix[codelen] = cp + 1;
			if (cp >= 1280) return -1;
			syms[cp] = static_cast<uint8_t>(sym);
		}
	}
	return num_symbols;
}

struct KrakenBitReader2 {
	size_t p = 0;
	size_t p_end = 0;
	int32_t bit_pos = 0;
};

const uint32_t kKrakenRiceVal[256] {
	0x80000000, 0x00000007, 0x10000006, 0x00000006, 0x20000005, 0x00000105, 0x10000005, 0x00000005, 0x30000004, 0x00000204, 0x10000104,
	0x00000104, 0x20000004, 0x00010004, 0x10000004, 0x00000004, 0x40000003, 0x00000303, 0x10000203, 0x00000203, 0x20000103, 0x00010103,
	0x10000103, 0x00000103, 0x30000003, 0x00020003, 0x10010003, 0x00010003, 0x20000003, 0x01000003, 0x10000003, 0x00000003, 0x50000002,
	0x00000402, 0x10000302, 0x00000302, 0x20000202, 0x00010202, 0x10000202, 0x00000202, 0x30000102, 0x00020102, 0x10010102, 0x00010102,
	0x20000102, 0x01000102, 0x10000102, 0x00000102, 0x40000002, 0x00030002, 0x10020002, 0x00020002, 0x20010002, 0x01010002, 0x10010002,
	0x00010002, 0x30000002, 0x02000002, 0x11000002, 0x01000002, 0x20000002, 0x00000012, 0x10000002, 0x00000002, 0x60000001, 0x00000501,
	0x10000401, 0x00000401, 0x20000301, 0x00010301, 0x10000301, 0x00000301, 0x30000201, 0x00020201, 0x10010201, 0x00010201, 0x20000201,
	0x01000201, 0x10000201, 0x00000201, 0x40000101, 0x00030101, 0x10020101, 0x00020101, 0x20010101, 0x01010101, 0x10010101, 0x00010101,
	0x30000101, 0x02000101, 0x11000101, 0x01000101, 0x20000101, 0x00000111, 0x10000101, 0x00000101, 0x50000001, 0x00040001, 0x10030001,
	0x00030001, 0x20020001, 0x01020001, 0x10020001, 0x00020001, 0x30010001, 0x02010001, 0x11010001, 0x01010001, 0x20010001, 0x00010011,
	0x10010001, 0x00010001, 0x40000001, 0x03000001, 0x12000001, 0x02000001, 0x21000001, 0x01000011, 0x11000001, 0x01000001, 0x30000001,
	0x00000021, 0x10000011, 0x00000011, 0x20000001, 0x00001001, 0x10000001, 0x00000001, 0x70000000, 0x00000600, 0x10000500, 0x00000500,
	0x20000400, 0x00010400, 0x10000400, 0x00000400, 0x30000300, 0x00020300, 0x10010300, 0x00010300, 0x20000300, 0x01000300, 0x10000300,
	0x00000300, 0x40000200, 0x00030200, 0x10020200, 0x00020200, 0x20010200, 0x01010200, 0x10010200, 0x00010200, 0x30000200, 0x02000200,
	0x11000200, 0x01000200, 0x20000200, 0x00000210, 0x10000200, 0x00000200, 0x50000100, 0x00040100, 0x10030100, 0x00030100, 0x20020100,
	0x01020100, 0x10020100, 0x00020100, 0x30010100, 0x02010100, 0x11010100, 0x01010100, 0x20010100, 0x00010110, 0x10010100, 0x00010100,
	0x40000100, 0x03000100, 0x12000100, 0x02000100, 0x21000100, 0x01000110, 0x11000100, 0x01000100, 0x30000100, 0x00000120, 0x10000110,
	0x00000110, 0x20000100, 0x00001100, 0x10000100, 0x00000100, 0x60000000, 0x00050000, 0x10040000, 0x00040000, 0x20030000, 0x01030000,
	0x10030000, 0x00030000, 0x30020000, 0x02020000, 0x11020000, 0x01020000, 0x20020000, 0x00020010, 0x10020000, 0x00020000, 0x40010000,
	0x03010000, 0x12010000, 0x02010000, 0x21010000, 0x01010010, 0x11010000, 0x01010000, 0x30010000, 0x00010020, 0x10010010, 0x00010010,
	0x20010000, 0x00011000, 0x10010000, 0x00010000, 0x50000000, 0x04000000, 0x13000000, 0x03000000, 0x22000000, 0x02000010, 0x12000000,
	0x02000000, 0x31000000, 0x01000020, 0x11000010, 0x01000010, 0x21000000, 0x01001000, 0x11000000, 0x01000000, 0x40000000, 0x00000030,
	0x10000020, 0x00000020, 0x20000010, 0x00001010, 0x10000010, 0x00000010, 0x30000000, 0x00002000, 0x10001000, 0x00001000, 0x20000000,
	0x00100000, 0x10000000, 0x00000000,
};

const uint8_t kKrakenRiceLen[256] {
	0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2,
	3, 2, 3, 3, 4, 1, 2, 2, 3, 2, 3,
	3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 1,
	2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4,
	3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4,
	5, 3, 4, 4, 5, 4, 5, 5, 6, 1, 2,
	2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3,
	4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5,
	3, 4, 4, 5, 4, 5, 5, 6, 2, 3, 3,
	4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5,
	5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4,
	5, 5, 6, 5, 6, 6, 7, 1, 2, 2, 3,
	2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4,
	5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4,
	4, 5, 4, 5, 5, 6, 2, 3, 3, 4, 3,
	4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
	3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5,
	6, 5, 6, 6, 7, 2, 3, 3, 4, 3, 4,
	4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3,
	4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6,
	5, 6, 6, 7, 3, 4, 4, 5, 4, 5, 5,
	6, 4, 5, 5, 6, 5, 6, 6, 7, 4, 5,
	5, 6, 5, 6, 6, 7, 5, 6, 6, 7, 6,
	7, 7, 8,
};


bool KrakenGolombLengths(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_cap, size_t size,
		KrakenBitReader2& br) {
	size_t p = br.p;
	size_t p_end = br.p_end;
	size_t dst_pos = 0;
	if (p >= p_end) return false;
	int32_t count = -br.bit_pos;
	uint32_t v = NapsAtByte(src, src_len, p) & NapsShr32(255u, std::max(br.bit_pos, 0));
	p += 1;
	while (true) {
		if (v == 0) {
			count += 8;
		} else {
			uint32_t x = kKrakenRiceVal[v];
			NapsWriteLe32Bounded(dst, dst_cap, dst_pos, static_cast<uint32_t>(count) + (x & 0x0F0F0F0Fu));
			NapsWriteLe32Bounded(dst, dst_cap, dst_pos + 4, (x >> 4) & 0x0F0F0F0Fu);
			dst_pos += kKrakenRiceLen[v];
			if (dst_pos >= size) break;
			count = static_cast<int32_t>(x >> 28);
		}
		if (p >= p_end) return false;
		v = NapsAtByte(src, src_len, p);
		p += 1;
	}
	if (dst_pos > size) {
		for (size_t i = 0; i < dst_pos - size; ++i) v &= v - 1;
	}
	int32_t bitpos = 0;
	if ((v & 1u) == 0) {
		p -= 1;
		bitpos = 8 - static_cast<int32_t>(NapsBsf32(v));
	}
	br.p = p;
	br.bit_pos = bitpos;
	return true;
}

bool KrakenGolombBits(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_cap, size_t size,
		int32_t bitcount, KrakenBitReader2& br) {
	if (bitcount == 0) return true;
	size_t dst_pos = 0;
	size_t p = br.p;
	int32_t bitpos = br.bit_pos;
	size_t bits_required = static_cast<size_t>(std::max(bitpos, 0)) + static_cast<size_t>(bitcount) * size;
	size_t bytes_required = (bits_required + 7) / 8;
	if (p > br.p_end || bytes_required > br.p_end - p) return false;
	br.p = p + (bits_required >> 3);
	br.bit_pos = static_cast<int32_t>(bits_required & 7);
	uint64_t bak = NapsReadLe64Bounded(dst, dst_cap, size);
	while (dst_pos < size) {
		uint64_t cur = NapsReadLe64Bounded(dst, dst_cap, dst_pos);
		uint64_t spread = 0;
		if (bitcount == 1) {
			uint64_t bits = static_cast<uint8_t>(NapsShr32(NapsBswap32(NapsReadLe32Bounded(src, src_len, p)), 24 - bitpos));
			p += 1;
			bits = (bits | (bits << 28)) & 0xF0000000FULL;
			bits = (bits | (bits << 14)) & 0x3000300030003ULL;
			bits = (bits | (bits << 7)) & 0x0101010101010101ULL;
			spread = cur * 2 + NapsBswap64(bits);
		} else if (bitcount == 2) {
			uint64_t bits = static_cast<uint16_t>(NapsShr32(NapsBswap32(NapsReadLe32Bounded(src, src_len, p)), 16 - bitpos));
			p += 2;
			bits = (bits | (bits << 24)) & 0xFF000000FFULL;
			bits = (bits | (bits << 12)) & 0xF000F000F000FULL;
			bits = (bits | (bits << 6)) & 0x0303030303030303ULL;
			spread = cur * 4 + NapsBswap64(bits);
		} else {
			uint64_t bits = static_cast<uint64_t>(NapsShr32(NapsBswap32(NapsReadLe32Bounded(src, src_len, p)), 8 - bitpos) & 0xFFFFFFu);
			p += 3;
			bits = (bits | (bits << 20)) & 0xFFF00000FFFULL;
			bits = (bits | (bits << 10)) & 0x3F003F003F003FULL;
			bits = (bits | (bits << 5)) & 0x0707070707070707ULL;
			spread = cur * 8 + NapsBswap64(bits);
		}
		NapsWriteLe64Bounded(dst, dst_cap, dst_pos, spread);
		dst_pos += 8;
	}
	NapsWriteLe64Bounded(dst, dst_cap, size, bak);
	return true;
}

struct KrakenRange {
	int32_t sym = 0;
	int32_t nn = 0;
};

int32_t KrakenHuffConvertRanges(KrakenRange ranges[128], int32_t num_symbols, int32_t p,
		const uint8_t* symlen, size_t start, KrakenBitReader& bits) {
	int32_t num_ranges = p >> 1;
	int32_t sym_idx = 0;
	size_t off = start;
	if ((p & 1) != 0) {
		bits.Refill();
		int32_t v = symlen[off];
		off += 1;
		if (v >= 8) return -1;
		uint32_t n = static_cast<uint32_t>(v + 1);
		sym_idx = static_cast<int32_t>(bits.ReadBitsNoRefill(n) + (1u << n) - 1u);
	}
	if (static_cast<size_t>(num_ranges) >= 128) return -1;
	int32_t syms_used = 0;
	for (int32_t i = 0; i < num_ranges; ++i) {
		bits.Refill();
		uint32_t v = symlen[off];
		if (v >= 9) return -1;
		int32_t num = static_cast<int32_t>(bits.ReadBitsNoRefillZero(v) + (1u << v));
		uint32_t v2 = symlen[off + 1];
		if (v2 >= 8) return -1;
		int32_t space = static_cast<int32_t>(bits.ReadBitsNoRefill(v2 + 1) + (1u << (v2 + 1)) - 1u);
		ranges[i].sym = sym_idx;
		ranges[i].nn = num;
		syms_used += num;
		sym_idx += num + space;
		off += 2;
	}
	if (sym_idx >= 256 || syms_used >= num_symbols || sym_idx + num_symbols - syms_used > 256) return -1;
	ranges[num_ranges].sym = sym_idx;
	ranges[num_ranges].nn = num_symbols - syms_used;
	return num_ranges + 1;
}

int32_t KrakenHuffReadNew(KrakenBitReader& bits, uint8_t syms[1280], uint32_t code_prefix[12]) {
	int32_t forced_bits = static_cast<int32_t>(bits.ReadBitsNoRefill(2));
	int32_t num_symbols = static_cast<int32_t>(bits.ReadBitsNoRefill(8)) + 1;
	int32_t fluff = bits.ReadFluff(num_symbols);
	std::vector<uint8_t> code_len(528, 0);
	int32_t adj = (24 - bits.bit_pos + 7) >> 3;
	int64_t p0 = static_cast<int64_t>(bits.p) - adj;
	if (p0 < 0) return -1;
	KrakenBitReader2 br2;
	br2.p = static_cast<size_t>(p0);
	br2.p_end = bits.bound;
	br2.bit_pos = (bits.bit_pos - 24) & 7;
	if (!KrakenGolombLengths(bits.b, bits.len, code_len.data(), code_len.size(),
			static_cast<size_t>(num_symbols + fluff), br2)) {
		return -1;
	}
	if (!KrakenGolombBits(bits.b, bits.len, code_len.data(), code_len.size(),
			static_cast<size_t>(num_symbols), forced_bits, br2)) {
		return -1;
	}
	bits.bit_pos = 24;
	bits.p = br2.p;
	bits.bits = 0;
	bits.Refill();
	bits.bits = NapsShl32(bits.bits, br2.bit_pos);
	bits.bit_pos += br2.bit_pos;

	uint32_t running_sum = 0x1e;
	for (int32_t i = 0; i < num_symbols; ++i) {
		int32_t v = code_len[static_cast<size_t>(i)];
		v = -(v & 1) ^ (v >> 1);
		int32_t cl = v + static_cast<int32_t>(running_sum >> 2) + 1;
		if (cl < 1 || cl > 11) return -1;
		code_len[static_cast<size_t>(i)] = static_cast<uint8_t>(cl);
		running_sum = static_cast<uint32_t>(static_cast<int32_t>(running_sum) + v);
	}

	KrakenRange ranges[128];
	int32_t n_ranges = KrakenHuffConvertRanges(ranges, num_symbols, fluff, code_len.data(),
			static_cast<size_t>(num_symbols), bits);
	if (n_ranges <= 0) return -1;
	size_t cp = 0;
	for (int32_t ri = 0; ri < n_ranges; ++ri) {
		int32_t sym = ranges[ri].sym;
		int32_t nn = ranges[ri].nn;
		while (nn != 0) {
			nn -= 1;
			size_t clen = code_len[cp];
			uint32_t slot = code_prefix[clen];
			code_prefix[clen] = slot + 1;
			if (slot >= 1280) return -1;
			syms[slot] = static_cast<uint8_t>(sym);
			sym += 1;
			cp += 1;
		}
	}
	return num_symbols;
}

bool KrakenDecodeHuff(const uint8_t* src, size_t len, uint8_t* out, size_t out_len, uint32_t type_div) {
	uint32_t prefix[12];
	for (int i = 0; i < 12; ++i) prefix[i] = kKrakenCodePrefixOrg[i];
	uint8_t syms[1280]{};
	KrakenBitReader bits = KrakenBitReader::Forward(src, len, 0, len);
	int32_t num_syms = 0;
	if (bits.ReadBitNoRefill() == 0) {
		num_syms = KrakenHuffReadOld(bits, syms, prefix);
	} else if (bits.ReadBitNoRefill() == 0) {
		num_syms = KrakenHuffReadNew(bits, syms, prefix);
	} else {
		return false;
	}
	if (num_syms < 1) return false;
	int32_t adj = (24 - bits.bit_pos) / 8;
	int64_t sp = static_cast<int64_t>(bits.p) - adj;
	if (sp < 0) return false;
	if (num_syms == 1) {
		std::memset(out, syms[0], out_len);
		return true;
	}
	KrakenHuffLut lut{};
	if (!KrakenHuffMakeLut(prefix, lut, syms)) return false;
	KrakenHuffLut rev{};
	for (uint32_t i = 0; i < 2048; ++i) {
		uint32_t r = NapsReverse11(i);
		rev.bits2len[i] = lut.bits2len[r];
		rev.bits2sym[i] = lut.bits2sym[r];
	}
	if (type_div == 1) {
		if (static_cast<size_t>(sp) + 3 > len) return false;
		size_t split_mid = size_t{src[sp]} | (size_t{src[sp + 1]} << 8);
		sp += 2;
		return KrakenDecodeBytesCore(src, len, out, 0, out_len, static_cast<size_t>(sp), len,
				static_cast<size_t>(sp) + split_mid, rev);
	}
	if (static_cast<size_t>(sp) + 6 > len) return false;
	size_t half = (out_len + 1) >> 1;
	size_t split_mid = size_t{src[sp]} | (size_t{src[sp + 1]} << 8) | (size_t{src[sp + 2]} << 16);
	sp += 3;
	if (split_mid > len - static_cast<size_t>(sp)) return false;
	size_t src_mid = static_cast<size_t>(sp) + split_mid;
	size_t split_left = size_t{src[sp]} | (size_t{src[sp + 1]} << 8);
	sp += 2;
	if (src_mid < static_cast<size_t>(sp) || src_mid - static_cast<size_t>(sp) < split_left + 2 || len - src_mid < 3) {
		return false;
	}
	size_t split_right = size_t{src[src_mid]} | (size_t{src[src_mid + 1]} << 8);
	if (len - (src_mid + 2) < split_right + 2) return false;
	return KrakenDecodeBytesCore(src, len, out, 0, half, static_cast<size_t>(sp), src_mid,
			static_cast<size_t>(sp) + split_left, rev) &&
		KrakenDecodeBytesCore(src, len, out, half, out_len, src_mid + 2, len, src_mid + 2 + split_right, rev);
}

KrakenStatus KrakenDecodeBytes(const uint8_t* src, size_t len, size_t output_cap,
		std::vector<uint8_t>& out, size_t& used) {
	out.clear();
	used = 0;
	if (len < 2) return KrakenStatus::Malformed;
	uint32_t chunk_type = (src[0] >> 4) & 7u;
	if (chunk_type == 0) {
		size_t size = 0;
		size_t sp = 0;
		if (src[0] >= 0x80) {
			size = (((size_t{src[0]}) << 8) | size_t{src[1]}) & 0xFFFu;
			sp = 2;
		} else {
			if (len < 3) return KrakenStatus::Malformed;
			size = (size_t{src[0]} << 16) | (size_t{src[1]} << 8) | size_t{src[2]};
			if ((size & ~0x3FFFFu) != 0) return KrakenStatus::Malformed;
			sp = 3;
		}
		if (size > output_cap || len - sp < size) return KrakenStatus::Malformed;
		out.assign(src + sp, src + sp + size);
		used = sp + size;
		return KrakenStatus::Ok;
	}
	size_t src_size = 0, dst_size = 0, sp = 0;
	if (src[0] >= 0x80) {
		if (len < 3) return KrakenStatus::Malformed;
		uint32_t bits = (uint32_t{src[0]} << 16) | (uint32_t{src[1]} << 8) | uint32_t{src[2]};
		src_size = bits & 0x3FFu;
		dst_size = src_size + ((bits >> 10) & 0x3FFu) + 1;
		sp = 3;
	} else {
		if (len < 5) return KrakenStatus::Malformed;
		uint32_t bits = (uint32_t{src[1]} << 24) | (uint32_t{src[2]} << 16) | (uint32_t{src[3]} << 8) | uint32_t{src[4]};
		src_size = bits & 0x3FFFFu;
		dst_size = ((((bits >> 18) | (uint32_t{src[0]} << 14)) & 0x3FFFFu) + 1);
		if (src_size >= dst_size) return KrakenStatus::Malformed;
		sp = 5;
	}
	if (len - sp < src_size || dst_size > output_cap) return KrakenStatus::Malformed;
	out.assign(dst_size, 0);
	if (chunk_type == 2 || chunk_type == 4) {
		if (!KrakenDecodeHuff(src + sp, src_size, out.data(), dst_size, chunk_type >> 1)) {
			return KrakenStatus::Malformed;
		}
	} else {
		return KrakenStatus::Unsupported;
	}
	used = sp + src_size;
	return KrakenStatus::Ok;
}

struct KrakenLzTable {
	std::vector<uint8_t> lit;
	std::vector<uint8_t> cmd;
	std::vector<int32_t> offs;
	std::vector<int32_t> lens;
};

bool KrakenUnpackOffsets(const uint8_t* src, size_t src_len, size_t bs_begin, size_t bs_end,
		bool excess_flag, size_t excess_count, const std::vector<uint8_t>& packed_offs,
		int32_t offs_scaling, const std::vector<uint8_t>& packed_extra,
		const std::vector<uint8_t>& packed_len, std::vector<int32_t>& offs_out,
		std::vector<int32_t>& len_out) {
	KrakenBitReader a = KrakenBitReader::Forward(src, src_len, bs_begin, bs_end);
	KrakenBitReader b = KrakenBitReader::Backward(src, src_len, bs_begin, bs_end);
	size_t u32_len = 0;
	if (!excess_flag) {
		if (b.bits < 0x2000u) return false;
		int32_t nn = 31 - static_cast<int32_t>(NapsBsr32(b.bits));
		b.bit_pos += nn;
		b.bits = NapsShl32(b.bits, nn);
		b.RefillB();
		nn += 1;
		u32_len = static_cast<size_t>(NapsShr32(b.bits, 32 - nn) - 1u);
		b.bit_pos += nn;
		b.bits = NapsShl32(b.bits, nn);
		b.RefillB();
	} else {
		for (uint8_t v : packed_len) {
			if (v == 255) ++u32_len;
		}
	}
	if (u32_len > 512) return false;
	if (offs_scaling == 0) {
		size_t i = 0;
		while (i < packed_offs.size()) {
			offs_out[i] = -static_cast<int32_t>(a.ReadDistance(packed_offs[i]));
			++i;
			if (i >= packed_offs.size()) break;
			offs_out[i] = -static_cast<int32_t>(b.ReadDistance(packed_offs[i]));
			++i;
		}
	} else {
		size_t i = 0;
		while (i < packed_offs.size()) {
			uint32_t cmd = packed_offs[i];
			if ((cmd >> 3) > 26) return false;
			uint32_t off = ((8u + (cmd & 7u)) << (cmd >> 3)) | a.ReadMoreThan24(cmd >> 3);
			offs_out[i] = 8 - static_cast<int32_t>(off);
			++i;
			if (i >= packed_offs.size()) break;
			uint32_t cmd2 = packed_offs[i];
			if ((cmd2 >> 3) > 26) return false;
			uint32_t off2 = ((8u + (cmd2 & 7u)) << (cmd2 >> 3)) | b.ReadMoreThan24(cmd2 >> 3);
			offs_out[i] = 8 - static_cast<int32_t>(off2);
			++i;
		}
		if (offs_scaling != 1) {
			if (packed_extra.size() != packed_offs.size()) return false;
			for (size_t i = 0; i < offs_out.size(); ++i) {
				offs_out[i] = static_cast<int32_t>(static_cast<int8_t>(packed_extra[i])) - offs_out[i] * offs_scaling;
			}
		}
	}

	uint32_t u32s[512]{};
	if (u32_len > 0) {
		KrakenBitReader ra;
		KrakenBitReader rb;
		KrakenBitReader* pa = nullptr;
		KrakenBitReader* pb = nullptr;
		if (excess_flag) {
			ra = KrakenBitReader::Forward(src, src_len, bs_end, bs_end + excess_count);
			rb = KrakenBitReader::Backward(src, src_len, bs_end, bs_end + excess_count);
			pa = &ra;
			pb = &rb;
		} else {
			pa = &a;
			pb = &b;
		}
		size_t i = 0;
		while (i + 1 < u32_len) {
			if (!pa->ReadLength(u32s[i]) || !pb->ReadLength(u32s[i + 1])) return false;
			i += 2;
		}
		if (i < u32_len && !pa->ReadLength(u32s[i])) return false;
	}
	size_t u = 0;
	for (size_t i = 0; i < packed_len.size(); ++i) {
		uint32_t v = packed_len[i];
		if (v == 255) {
			if (u >= u32_len) return false;
			v = u32s[u] + 255u;
			++u;
		}
		len_out[i] = static_cast<int32_t>(v + 3);
	}
	return u == u32_len;
}

KrakenStatus KrakenReadLzTable(const uint8_t* src, size_t len, size_t& sp, size_t dst_size,
		KrakenLzTable& table) {
	size_t src_end = len;
	bool excess_flag = false;
	size_t excess_count = 0;
	if (sp < src_end && (src[sp] & 0x80u) != 0) {
		uint8_t flag = src[sp];
		if ((flag & 0xC0u) == 0x80u) {
			sp += 1;
			excess_flag = true;
			excess_count = flag & 0x3Fu;
			if (excess_count > 0x1Fu) {
				if (sp >= src_end) return KrakenStatus::Malformed;
				excess_count += static_cast<size_t>(src[sp]) * 0x20u;
				sp += 1;
			}
			if (src_end < sp + excess_count) return KrakenStatus::Malformed;
			src_end -= excess_count;
		}
	}
	auto decode_region = [&](std::vector<uint8_t>& out) -> KrakenStatus {
		if (sp > src_end) return KrakenStatus::Malformed;
		size_t used = 0;
		KrakenStatus st = KrakenDecodeBytes(src + sp, src_end - sp, dst_size, out, used);
		if (st != KrakenStatus::Ok) return st;
		sp += used;
		return KrakenStatus::Ok;
	};
	KrakenStatus st = decode_region(table.lit);
	if (st != KrakenStatus::Ok) return st;
	st = decode_region(table.cmd);
	if (st != KrakenStatus::Ok) return st;
	if (src_end < sp || src_end - sp < 3) return KrakenStatus::Malformed;

	int32_t offs_scaling = 0;
	std::vector<uint8_t> packed_offs;
	std::vector<uint8_t> packed_extra;
	if ((src[sp] & 0x80u) != 0) {
		offs_scaling = static_cast<int32_t>(src[sp]) - 127;
		sp += 1;
		size_t used = 0;
		st = KrakenDecodeBytes(src + sp, src_end - sp, table.cmd.size(), packed_offs, used);
		if (st != KrakenStatus::Ok) return st;
		sp += used;
		if (offs_scaling != 1) {
			std::vector<uint8_t> extra;
			st = KrakenDecodeBytes(src + sp, src_end - sp, packed_offs.size(), extra, used);
			if (st != KrakenStatus::Ok) return st;
			if (extra.size() != packed_offs.size()) return KrakenStatus::Malformed;
			sp += used;
			packed_extra = std::move(extra);
		}
	} else {
		size_t used = 0;
		st = KrakenDecodeBytes(src + sp, src_end - sp, table.cmd.size(), packed_offs, used);
		if (st != KrakenStatus::Ok) return st;
		sp += used;
	}
	std::vector<uint8_t> packed_len;
	{
		size_t used = 0;
		st = KrakenDecodeBytes(src + sp, src_end - sp, dst_size >> 2, packed_len, used);
		if (st != KrakenStatus::Ok) return st;
		sp += used;
	}
	table.offs.assign(packed_offs.size(), 0);
	table.lens.assign(packed_len.size(), 0);
	if (!KrakenUnpackOffsets(src, len, sp, src_end, excess_flag, excess_count, packed_offs,
			offs_scaling, packed_extra, packed_len, table.offs, table.lens)) {
		return KrakenStatus::Malformed;
	}
	return KrakenStatus::Ok;
}

void KrakenCopyMatch(uint8_t* dst, size_t dst_total, size_t from, size_t to, size_t len) {
	for (size_t c = 0; c < len; ++c) {
		size_t src_index = from + c;
		dst[to + c] = src_index < dst_total ? dst[src_index] : 0;
	}
}

bool KrakenProcessType1(const KrakenLzTable& t, uint8_t* dst, size_t dst_total, size_t start, size_t end) {

	(void)dst_total;
	size_t cmd_i = 0, len_i = 0, lit_i = 0, offs_i = 0;
	size_t dst_pos = start;
	int32_t recent[7] = {0, 0, 0, -8, -8, -8, 0};
	while (cmd_i < t.cmd.size()) {
		uint32_t f = t.cmd[cmd_i++];
		size_t litlen = f & 3u;
		size_t offs_index = (f >> 6);
		uint32_t matchlen = (f >> 2) & 0xFu;
		if (litlen == 3) {
			if (len_i >= t.lens.size()) return false;
			litlen = static_cast<size_t>(t.lens[len_i++]);
		}
		recent[6] = offs_i < t.offs.size() ? t.offs[offs_i] : 0;
		if (litlen != 0) {
			if (lit_i + litlen > t.lit.size() || dst_pos + litlen > end) return false;
			std::memcpy(dst + dst_pos, t.lit.data() + lit_i, litlen);
			dst_pos += litlen;
			lit_i += litlen;
		}
		int32_t offset = recent[offs_index + 3];
		recent[offs_index + 3] = recent[offs_index + 2];
		recent[offs_index + 2] = recent[offs_index + 1];
		recent[offs_index + 1] = recent[offs_index];
		recent[3] = offset;
		offs_i += ((offs_index + 1) & 4) >> 2;
		int64_t from = static_cast<int64_t>(dst_pos) + offset;
		if (from < 0 || static_cast<size_t>(from) >= dst_pos) return false;
		size_t actual = 0;
		if (matchlen != 15) {
			actual = matchlen + 2;
		} else {
			if (len_i >= t.lens.size()) return false;
			actual = 14 + static_cast<size_t>(t.lens[len_i++]);
		}
		if (dst_pos + actual > end || static_cast<size_t>(from) + actual > dst_total) return false;
		KrakenCopyMatch(dst, dst_total, static_cast<size_t>(from), dst_pos, actual);
		dst_pos += actual;
	}
	if (offs_i != t.offs.size() || len_i != t.lens.size()) return false;
	size_t final_len = end - dst_pos;
	if (final_len != t.lit.size() - lit_i) return false;
	std::memcpy(dst + dst_pos, t.lit.data() + lit_i, final_len);
	return true;
}

bool KrakenProcessType0(const KrakenLzTable& t, uint8_t* dst, size_t dst_total, size_t start, size_t end) {

	size_t cmd_i = 0, len_i = 0, lit_i = 0, offs_i = 0;
	size_t dst_pos = start;
	int32_t recent[7] = {0, 0, 0, -8, -8, -8, 0};
	int32_t last_offset = -8;
	auto delta_literals = [&](size_t at, const uint8_t* lit, size_t count) {
		for (size_t c = 0; c < count; ++c) {
			int64_t back = static_cast<int64_t>(at + c) + last_offset;
			uint8_t prev = back >= 0 && static_cast<size_t>(back) < dst_total ? dst[static_cast<size_t>(back)] : 0;
			dst[at + c] = static_cast<uint8_t>(lit[c] + prev);
		}
	};
	while (cmd_i < t.cmd.size()) {
		uint32_t f = t.cmd[cmd_i++];
		size_t litlen = f & 3u;
		size_t offs_index = (f >> 6);
		uint32_t matchlen = (f >> 2) & 0xFu;
		if (litlen == 3) {
			if (len_i >= t.lens.size()) return false;
			litlen = static_cast<size_t>(t.lens[len_i++]);
		}
		recent[6] = offs_i < t.offs.size() ? t.offs[offs_i] : 0;
		if (litlen != 0) {
			if (lit_i + litlen > t.lit.size() || dst_pos + litlen > end) return false;
			delta_literals(dst_pos, t.lit.data() + lit_i, litlen);
			dst_pos += litlen;
			lit_i += litlen;
		}
		int32_t offset = recent[offs_index + 3];
		recent[offs_index + 3] = recent[offs_index + 2];
		recent[offs_index + 2] = recent[offs_index + 1];
		recent[offs_index + 1] = recent[offs_index];
		recent[3] = offset;
		last_offset = offset;
		offs_i += ((offs_index + 1) & 4) >> 2;
		size_t actual = 0;
		if (matchlen != 15) {
			actual = matchlen + 2;
		} else {
			if (len_i >= t.lens.size()) return false;
			actual = 14 + static_cast<size_t>(t.lens[len_i++]);
		}
		if (dst_pos + actual > end) return false;
		int64_t from = static_cast<int64_t>(dst_pos) + offset;
		if (from < 0 || static_cast<size_t>(from) >= dst_pos) return false;
		KrakenCopyMatch(dst, dst_total, static_cast<size_t>(from), dst_pos, actual);
		dst_pos += actual;
	}
	if (offs_i != t.offs.size() || len_i != t.lens.size()) return false;
	if (dst_pos + (t.lit.size() - lit_i) != end) return false;
	delta_literals(dst_pos, t.lit.data() + lit_i, t.lit.size() - lit_i);
	return true;
}

KrakenStatus KrakenDecodeChunk(const uint8_t* src, size_t len, uint8_t* dst, size_t dst_total,
		size_t dst_start, size_t dst_len, bool with_seed, uint32_t literal_mode) {
	size_t sp = 0;
	if (with_seed) {
		if (len < kKrakenSeedSize || dst_len < kKrakenSeedSize) return KrakenStatus::Malformed;
		std::memcpy(dst + dst_start, src, kKrakenSeedSize);
		sp = kKrakenSeedSize;
	}
	KrakenLzTable table;
	KrakenStatus st = KrakenReadLzTable(src, len, sp, dst_len, table);
	if (st != KrakenStatus::Ok) return st;
	size_t start = dst_start + (with_seed ? kKrakenSeedSize : 0);
	size_t end = dst_start + dst_len;
	bool ok = false;
	if (literal_mode == 1) ok = KrakenProcessType1(table, dst, dst_total, start, end);
	else if (literal_mode == 0) ok = KrakenProcessType0(table, dst, dst_total, start, end);
	return ok ? KrakenStatus::Ok : KrakenStatus::Malformed;
}

KrakenStatus KrakenDecodeSubChunk(const uint8_t* src, size_t len, uint8_t* dst, size_t dst_total,
		size_t dst_start, size_t dst_len, bool lz, bool restart, uint32_t literal_mode) {
	if (dst_start + dst_len > dst_total) return KrakenStatus::Malformed;
	if (len == dst_len) {
		std::memcpy(dst + dst_start, src, dst_len);
		return KrakenStatus::Ok;
	}
	if (lz) {
		KrakenStatus cst = KrakenDecodeChunk(src, len, dst, dst_total, dst_start, dst_len, restart, literal_mode);
		return cst;
	}
	std::vector<uint8_t> decoded;
	size_t used = 0;
	KrakenStatus st = KrakenDecodeBytes(src, len, dst_len, decoded, used);
	if (st != KrakenStatus::Ok) return st;
	if (used != len || decoded.size() != dst_len) return KrakenStatus::Malformed;
	std::memcpy(dst + dst_start, decoded.data(), dst_len);
	return KrakenStatus::Ok;
}

KrakenStatus KrakenDecodeBlock(const uint8_t* payload, size_t payload_len, uint32_t flags,
		uint32_t first_chunk_comp, uint8_t* dst, size_t dst_len) {
	if (dst_len == 0) return payload_len == 0 ? KrakenStatus::Ok : KrakenStatus::Malformed;
	auto sub_lit = [&](uint32_t bit) -> uint32_t { return (flags & bit) != 0 ? 0u : 1u; };
	bool one_chunk = first_chunk_comp == 0 || first_chunk_comp >= payload_len || dst_len <= kKrakenChunkMax;
	if (one_chunk) {
		return KrakenDecodeSubChunk(payload, payload_len, dst, dst_len, 0, dst_len,
			(flags & kKrakenChunk0NewLz) != 0, true, sub_lit(kKrakenChunk0SubLit));
	}
	size_t chunk0_dst = std::min(dst_len, kKrakenChunkMax);
	size_t chunk1_dst = dst_len - chunk0_dst;
	size_t chunk0_comp = first_chunk_comp;
	size_t chunk1_comp = payload_len - chunk0_comp;
	if (chunk1_dst == 0 && chunk1_comp != 0) return KrakenStatus::Malformed;
	KrakenStatus st = KrakenDecodeSubChunk(payload, chunk0_comp, dst, dst_len, 0, chunk0_dst,
		(flags & kKrakenChunk0NewLz) != 0, true, sub_lit(kKrakenChunk0SubLit));
	if (st != KrakenStatus::Ok) return st;
	if (chunk1_dst > 0) {
		return KrakenDecodeSubChunk(payload + chunk0_comp, chunk1_comp, dst, dst_len, chunk0_dst, chunk1_dst,
			(flags & kKrakenChunk1NewLz) != 0, (flags & kKrakenChunk1Restart) != 0, sub_lit(kKrakenChunk1SubLit));
	}
	return KrakenStatus::Ok;
}

// ---- Outer signed PFS (holds pfs_image.dat + naps_pkg_layout.dat) ----

struct NapsOuterInode {
	uint64_t size = 0;
	uint64_t direct[12]{};
	uint64_t indirect[5]{};
};
struct NapsDirent {
	uint32_t ino = 0;
	uint32_t kind = 0;
	std::string name;
};

bool NapsParseDirents(const uint8_t* data, size_t len, size_t block_size, std::vector<NapsDirent>& out) {
	out.clear();
	size_t pos = 0;
	while (pos < len) {
		size_t rem = len - pos;
		if (rem < 16) {
			for (size_t i = pos; i < len; ++i) {
				if (data[i] != 0) return false;
			}
			return true;
		}
		uint32_t ino = NapsLe32(data, pos);
		uint32_t kind = NapsLe32(data, pos + 4);
		uint32_t nlen = NapsLe32(data, pos + 8);
		uint32_t rec = NapsLe32(data, pos + 12);
		if (ino == 0 && kind == 0 && nlen == 0 && rec == 0) {
			if (block_size == 0) return false;
			size_t skip = block_size - (pos % block_size);
			pos += std::min(skip, rem);
			continue;
		}
		if (rec < 16 || rec > 0x1000 || nlen > rec - 16 || pos + rec > len) return false;
		std::string name;
		for (uint32_t i = 0; i < nlen; ++i) {
			char c = static_cast<char>(data[pos + 16 + i]);
			if (c == '\0') break;
			name += c;
		}
		if (name.empty()) return false;
		out.push_back({ino, kind, name});
		pos += rec;
	}
	return true;
}

class NapsOuterPfs {
public:
	bool Open(std::ifstream& f, uint64_t seg_off, uint64_t seg_size, uint64_t sb_off) {
		f_ = &f;
		seg_off_ = seg_off;
		seg_size_ = seg_size;
		uint64_t at = sb_off;
		if (at < seg_off || at > seg_off + seg_size || seg_size < 0x400 ||
				at + 0x400 > seg_off + seg_size) {
			at = seg_off;
		}
		uint8_t sb[0x400]{};
		if (!ReadAt(f, at, sb, sizeof(sb))) return false;
		uint64_t version = NapsLe64(sb, 0);
		uint64_t magic = NapsLe64(sb, 8);
		if (magic != PFS_FORMAT_MAGIC || (version != 1 && version != 2)) return false;
		uint16_t mode = NapsLe16(sb, 0x1C);
		block_size_ = NapsLe32(sb, 0x20);
		if (block_size_ == 0 || block_size_ > (1u << 20) || (block_size_ % 0x1000) != 0) return false;
		if ((mode & PFS_MODE_ENCRYPTED) != 0 && std::memcmp(sb + 0x370, "PPRPLAIN-NOAUTH!", 16) != 0) return false;
		uint64_t dinode_count = NapsLe64(sb, 0x30);
		if (dinode_count == 0 || dinode_count > (1ull << 20)) return false;
		uint64_t dinode_block_count = std::max<uint64_t>(NapsLe64(sb, 0x40), 1);
		uint64_t inode_table_block = NapsLe64(sb, 0xD8);
		bool is_signed = (mode & PFS_MODE_SIGNED) != 0;
		bool is64 = (mode & PFS_MODE_64BIT_INODES) != 0;
		if (is_signed && !is64) {
			inode_size_ = 0x2C8; first_ptr_ = 0x64; stride_ = 36; ptr_at_ = 32; ptr64_ = false;
		} else if (is_signed && is64) {
			inode_size_ = 0x310; first_ptr_ = 0x68; stride_ = 40; ptr_at_ = 32; ptr64_ = true;
		} else if (!is64) {
			inode_size_ = 0xA8; first_ptr_ = 0x64; stride_ = 4; ptr_at_ = 0; ptr64_ = false;
		} else {
			inode_size_ = 0x100; first_ptr_ = 0x68; stride_ = 8; ptr_at_ = 0; ptr64_ = true;
		}
		if (dinode_block_count > seg_size / block_size_) return false;
		uint64_t table_len = dinode_block_count * block_size_;
		if (inode_table_block > seg_size / block_size_) return false;
		uint64_t table_off = seg_off + inode_table_block * block_size_;
		if (table_len > seg_size || table_off + table_len > seg_off + seg_size) return false;
		std::vector<uint8_t> table(static_cast<size_t>(table_len));
		if (!ReadAt(f, table_off, table.data(), table.size())) return false;
		size_t per_block = block_size_ / inode_size_;
		inodes_.resize(static_cast<size_t>(dinode_count));
		for (uint32_t i = 0; i < dinode_count; ++i) {
			size_t base = (i / per_block) * block_size_ + (i % per_block) * inode_size_;
			if (base + inode_size_ > table.size()) return false;
			const uint8_t* rec = table.data() + base;
			NapsOuterInode ino;
			ino.size = NapsLe64(rec, 8);
			const uint8_t* ptrs = rec + first_ptr_;
			for (size_t j = 0; j < 12; ++j) ino.direct[j] = Pointer(ptrs, j);
			for (size_t j = 0; j < 5; ++j) ino.indirect[j] = Pointer(ptrs, 12 + j);
			inodes_[i] = ino;
		}
		return true;
	}

	uint64_t InodeSize(uint32_t ino) const { return ino < inodes_.size() ? inodes_[ino].size : 0; }
	uint32_t BlockSize() const { return block_size_; }

	bool ReadOuterAt(uint32_t ino, uint64_t offset, uint8_t* buf, size_t n) {
		if (ino >= inodes_.size()) return false;
		uint64_t size = inodes_[ino].size;
		if (offset > size || n > size - offset) return false;
		const std::vector<uint64_t>* blocks = BlocksFor(ino);
		if (blocks == nullptr) return false;
		size_t done = 0;
		while (done < n) {
			uint64_t pos = offset + done;
			size_t index = static_cast<size_t>(pos / block_size_);
			size_t within = static_cast<size_t>(pos % block_size_);
			if (index >= blocks->size()) return false;
			size_t run = 1;
			while (index + run < blocks->size() && (*blocks)[index + run] == (*blocks)[index] + run) ++run;
			uint64_t avail = static_cast<uint64_t>(run) * block_size_ - within;
			size_t take = static_cast<size_t>(std::min<uint64_t>(avail, n - done));
			uint64_t at = seg_off_ + (*blocks)[index] * block_size_ + within;
			if (!::ReadAt(*f_, at, buf + done, take)) return false;
			done += take;
		}
		return true;
	}

	bool ReadAll(uint32_t ino, std::vector<uint8_t>& out) {
		out.clear();
		if (ino >= inodes_.size()) return false;
		uint64_t size = inodes_[ino].size;
		if (size > (1ull << 30)) return false;
		out.resize(static_cast<size_t>(size));
		if (size == 0) return true;
		return ReadOuterAt(ino, 0, out.data(), out.size());
	}

	bool Find(const std::string& name, uint32_t& ino_out) {
		std::vector<char> seen(inodes_.size(), 0);
		std::vector<uint32_t> stack{0};
		while (!stack.empty()) {
			uint32_t dir = stack.back();
			stack.pop_back();
			if (dir >= inodes_.size() || seen[dir]) continue;
			seen[dir] = 1;
			if (inodes_[dir].size > (8ull << 20)) return false;
			std::vector<uint8_t> bytes;
			if (!ReadAll(dir, bytes)) return false;
			std::vector<NapsDirent> entries;
			if (!NapsParseDirents(bytes.data(), bytes.size(), block_size_, entries)) return false;
			for (const auto& e : entries) {
				if (e.ino >= inodes_.size() || e.name == "." || e.name == "..") continue;
				if (e.kind == DIRENT_TYPE_DIRECTORY) {
					stack.push_back(e.ino);
				} else if (e.kind == DIRENT_TYPE_FILE && e.name == name) {
					ino_out = e.ino;
					return true;
				}
			}
		}
		return false;
	}

private:
	uint64_t Pointer(const uint8_t* base, size_t index) const {
		size_t at = index * stride_ + ptr_at_;
		return ptr64_ ? NapsLe64(base, at) : NapsLe32(base, at);
	}

	bool WalkIndirect(uint64_t block, int depth, uint64_t count, std::vector<uint64_t>& out) {
		uint64_t total_blocks = seg_size_ / block_size_;
		if (block >= std::max<uint64_t>(total_blocks, 1) && !(total_blocks == 0 && block == 0)) {
			// Block 0 is a valid data-first pointer; only reject past the end.
			if (block >= total_blocks) return false;
		}
		std::vector<uint8_t> buf(block_size_);
		if (!ReadAt(*f_, seg_off_ + block * block_size_, buf.data(), buf.size())) return false;
		size_t per_block = block_size_ / stride_;
		for (size_t i = 0; i < per_block; ++i) {
			if (out.size() >= count) return true;
			uint64_t p = Pointer(buf.data(), i);
			if (depth == 0) {
				out.push_back(p);
			} else if (!WalkIndirect(p, depth - 1, count, out)) {
				return false;
			}
		}
		return true;
	}

	const std::vector<uint64_t>* BlocksFor(uint32_t ino) {
		auto it = blocks_cache_.find(ino);
		if (it != blocks_cache_.end()) return &it->second;
		if (ino >= inodes_.size()) return nullptr;
		const NapsOuterInode& inode = inodes_[ino];
		if (inode.size > seg_size_) return nullptr;
		uint64_t count = (inode.size + block_size_ - 1) / block_size_;
		std::vector<uint64_t> out;
		out.reserve(static_cast<size_t>(std::min<uint64_t>(count, 12)));
		for (uint64_t i = 0; i < std::min<uint64_t>(count, 12); ++i) out.push_back(inode.direct[static_cast<size_t>(i)]);
		int level = 0;
		while (out.size() < count) {
			if (level >= 3) return nullptr;
			if (!WalkIndirect(inode.indirect[level], level, count, out)) return nullptr;
			++level;
		}
		auto inserted = blocks_cache_.emplace(ino, std::move(out));
		return &inserted.first->second;
	}

	std::ifstream* f_ = nullptr;
	uint64_t seg_off_ = 0;
	uint64_t seg_size_ = 0;
	uint32_t block_size_ = 0;
	size_t inode_size_ = 0;
	size_t first_ptr_ = 0;
	size_t stride_ = 0;
	size_t ptr_at_ = 0;
	bool ptr64_ = false;
	std::vector<NapsOuterInode> inodes_;
	std::map<uint32_t, std::vector<uint64_t>> blocks_cache_;
};

// ---- naps_pkg_layout.dat ----

constexpr uint64_t kNapsUblockSize = 0x40000;
constexpr uint8_t kNapsKindMount = 0x40;

struct NapsCounts {
	uint32_t num_files = 0;
	uint8_t compression_type = 0;
	uint32_t num_keys = 0;
	uint32_t num_shuffle = 0;
	uint32_t num_ublocks = 0;
	uint32_t num_outer_blocks = 0;
	uint32_t num_cblock_info = 0;
};
struct NapsFileOff {
	uint8_t kind = 0;
	uint64_t off = 0;
};
struct NapsCblock {
	bool run = false;
	uint32_t coff = 0;
	uint32_t even_comp = 0;
	uint8_t kde = 0;
	uint8_t shuffle = 0;
	uint32_t start = 0;
	uint64_t RunOnDisk(const NapsCblock& first) const {
		return static_cast<uint64_t>(start / 2) * kNapsUblockSize + first.coff;
	}
};
struct NapsUBlock {
	uint64_t logical = 0;
	uint64_t on_disk = 0;
	uint32_t comp = 0;
	uint32_t uncomp = 0;
	bool kraken = false;
	uint32_t even = 0;
	uint32_t flags = 0;
};
struct NapsLayout {
	NapsCounts counts;
	std::vector<NapsFileOff> offs;
	uint64_t mount = 0;
	std::vector<std::vector<NapsCblock>> candidates;
};

size_t NapsAlignUp(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

NapsCblock NapsDecodeCblock(const uint8_t* raw) {
	uint64_t lo = NapsLe64(raw, 0);
	uint64_t hi = raw[8];
	NapsCblock c;
	c.coff = static_cast<uint32_t>(lo & 0x3FFFFu);
	if (((lo >> 18) & 1u) == 0) {
		c.run = false;
		c.even_comp = static_cast<uint32_t>((lo >> 38) & 0x1FFFFu) + 1;
		c.kde = static_cast<uint8_t>((lo >> 56) & 7u);
		c.shuffle = static_cast<uint8_t>((lo >> 59) & 0xFu);
	} else {
		c.run = true;
		c.start = static_cast<uint32_t>(((lo >> 49) & 0x7FFFu) | ((hi & 0x1FFu) << 15));
	}
	return c;
}

bool NapsParseLayout(const std::vector<uint8_t>& blob, NapsLayout& out) {
	if (blob.size() < 16) return false;
	uint64_t w0 = NapsLe64(blob.data(), 0);
	uint64_t w1 = NapsLe64(blob.data(), 8);
	NapsCounts c;
	c.num_files = static_cast<uint32_t>(w0 & 0xFFFFFFu) + 1;
	c.compression_type = static_cast<uint8_t>((w0 >> 24) & 3u);
	c.num_keys = static_cast<uint32_t>((w0 >> 26) & 3u) + 1;
	c.num_shuffle = static_cast<uint32_t>((w0 >> 28) & 0xFu);
	c.num_ublocks = static_cast<uint32_t>((w0 >> 32) & 0xFFFFFFu);
	c.num_outer_blocks = static_cast<uint32_t>(w1 & 0xFFFFFFu);
	c.num_cblock_info = static_cast<uint32_t>((w1 >> 24) & 0xFFFFFFu) + 2;
	out.counts = c;
	size_t pos = 16 + static_cast<size_t>(c.num_outer_blocks) * 8 + static_cast<size_t>(c.num_shuffle) * 8;
	size_t fbytes = static_cast<size_t>(c.num_files) * 6;
	if (pos > blob.size() || fbytes > blob.size() - pos) return false;
	out.offs.clear();
	out.offs.reserve(c.num_files);
	for (uint32_t i = 0; i < c.num_files; ++i) {
		const uint8_t* rec = blob.data() + pos + static_cast<size_t>(i) * 6;
		uint64_t off = 0;
		for (int b = 0; b < 5; ++b) off |= static_cast<uint64_t>(rec[b]) << (8 * b);
		out.offs.push_back({rec[5], off});
	}
	size_t fidx_end = pos + fbytes;
	size_t num_u2c = (static_cast<size_t>(c.num_ublocks) + 8) >> 3;
	size_t starts[2];
	starts[0] = NapsAlignUp(NapsAlignUp(fidx_end, 16) + num_u2c * 10, 8);
	starts[1] = NapsAlignUp(fidx_end + num_u2c * 10, 8);
	uint64_t image_size = static_cast<uint64_t>(c.num_outer_blocks) * 0x10000u;
	out.candidates.clear();
	for (int s = 0; s < 2; ++s) {
		if (s == 1 && starts[1] == starts[0]) continue;
		size_t start = starts[s];
		size_t need = static_cast<size_t>(c.num_cblock_info) * 9;
		if (start > blob.size() || need > blob.size() - start) continue;
		std::vector<NapsCblock> recs;
		recs.reserve(c.num_cblock_info);
		for (uint32_t i = 0; i < c.num_cblock_info; ++i) {
			recs.push_back(NapsDecodeCblock(blob.data() + start + static_cast<size_t>(i) * 9));
		}
		bool valid = true;
		for (size_t i = 0; i < recs.size(); ++i) {
			if (!recs[i].run) continue;
			if (i + 1 >= recs.size() || recs[i + 1].run || recs[i].RunOnDisk(recs[i + 1]) >= image_size) {
				valid = false;
				break;
			}
		}
		if (valid) out.candidates.push_back(std::move(recs));
	}
	if (out.candidates.empty()) return false;
	std::stable_sort(out.offs.begin(), out.offs.end(),
			[](const NapsFileOff& a, const NapsFileOff& b) { return a.off < b.off; });
	out.mount = 0;
	for (auto it = out.offs.rbegin(); it != out.offs.rend(); ++it) {
		if (it->kind == kNapsKindMount) { out.mount = it->off; break; }
	}
	return out.mount != 0;
}

uint64_t NapsNextBoundary(const NapsLayout& lay, uint64_t cur) {
	size_t lo = 0, hi = lay.offs.size();
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (lay.offs[mid].off <= cur) lo = mid + 1; else hi = mid;
	}
	if (lo >= lay.offs.size()) return lay.mount;
	return std::min<uint64_t>(lay.offs[lo].off, lay.mount);
}

const NapsFileOff* NapsFirstAtOrAfter(const NapsLayout& lay, uint64_t off) {
	size_t lo = 0, hi = lay.offs.size();
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (lay.offs[mid].off < off) lo = mid + 1; else hi = mid;
	}
	return lo < lay.offs.size() ? &lay.offs[lo] : nullptr;
}

bool NapsWalkBlocks(const NapsLayout& lay, const std::vector<NapsCblock>& recs,
		std::vector<NapsUBlock>& out) {
	out.clear();
	uint64_t on_disk = 0;
	uint64_t uncomp = 0;
	auto append_sparse = [&]() -> bool {
		while (uncomp < lay.mount) {
			const NapsFileOff* e = NapsFirstAtOrAfter(lay, uncomp);
			if (e == nullptr || e->kind != kNapsKindMount || e->off != uncomp) return true;
			uint64_t end = NapsNextBoundary(lay, uncomp);
			uint64_t len = std::min<uint64_t>(kNapsUblockSize, end - uncomp);
			if (len == 0) return false;
			out.push_back({uncomp, 0, 0, static_cast<uint32_t>(len), false, 0, 0});
			uncomp += len;
		}
		return true;
	};
	size_t i = 0;
	while (i < recs.size()) {
		const NapsCblock& rec = recs[i];
		if (rec.run) {
			if (i + 1 >= recs.size() || recs[i + 1].run) return false;
			on_disk = rec.RunOnDisk(recs[i + 1]);
			++i;
			continue;
		}
		if (!append_sparse()) return false;
		if (uncomp >= lay.mount || i + 1 >= recs.size()) break;
		uint64_t fend = NapsNextBoundary(lay, uncomp);
		uint64_t ulen64 = std::min<uint64_t>(kNapsUblockSize, fend > uncomp ? fend - uncomp : 0);
		if (ulen64 == 0) break;
		int64_t diff = static_cast<int64_t>(recs[i + 1].coff) - static_cast<int64_t>(rec.coff);
		if (diff <= 0) diff += static_cast<int64_t>(kNapsUblockSize);
		uint32_t comp = static_cast<uint32_t>(diff);
		uint32_t ulen = static_cast<uint32_t>(ulen64);
		NapsUBlock b;
		b.logical = uncomp;
		b.on_disk = on_disk;
		b.comp = comp;
		b.uncomp = ulen;
		b.kraken = ((rec.kde & 2u) != 0) || comp != ulen;
		b.even = rec.even_comp;
		b.flags = static_cast<uint32_t>(rec.kde) | (static_cast<uint32_t>(rec.shuffle) << 4);
		out.push_back(b);
		on_disk += comp;
		uncomp += ulen;
		if (uncomp >= lay.mount) break;
		++i;
	}
	if (!append_sparse()) return false;
	return uncomp == lay.mount;
}

// ---- Inner image (pfs_image.dat logical tree) ----

struct NapsInnerFile {
	std::string path;
	uint64_t logical = 0;
	uint64_t size = 0;
};

class NapsInnerImage {
public:
	bool Open(NapsOuterPfs& outer, uint32_t image_ino, const std::vector<uint8_t>& naps_blob) {
		outer_ = &outer;
		image_ino_ = image_ino;
		NapsLayout lay;
		if (!NapsParseLayout(naps_blob, lay)) {
			LOGF("PKG: NAPS layout parse failed");
			return false;
		}
		mount_ = lay.mount;
		std::vector<NapsUBlock> chosen;
		int successes = 0;
		for (const auto& cand : lay.candidates) {
			std::vector<NapsUBlock> blocks;
			if (NapsWalkBlocks(lay, cand, blocks)) {
				chosen = std::move(blocks);
				++successes;
			}
		}
		if (successes != 1) {
			LOGF("PKG: NAPS block walk produced %d valid placements (need exactly 1)", successes);
			return false;
		}
		blocks_ = std::move(chosen);
		boundaries_.clear();
		boundaries_.reserve(lay.offs.size());
		for (const auto& o : lay.offs) boundaries_.push_back(o.off);
		uint64_t image_size = outer.InodeSize(image_ino);
		stored_count_ = kraken_count_ = sparse_count_ = 0;
		for (const auto& b : blocks_) {
			if (b.comp == 0) {
				++sparse_count_;
			} else if (b.kraken) {
				++kraken_count_;
			} else {
				++stored_count_;
			}
			if (b.on_disk > image_size || b.comp > image_size - b.on_disk) {
				LOGF("PKG: NAPS block at logical 0x%llX runs past pfs_image.dat",
					static_cast<unsigned long long>(b.logical));
				return false;
			}
		}
		LOGF("PKG: NAPS inner image mount=0x%llX blocks=%zu stored=%zu kraken=%zu sparse=%zu",
			static_cast<unsigned long long>(mount_), blocks_.size(), stored_count_, kraken_count_, sparse_count_);
		return true;
	}

	bool Files(std::vector<NapsInnerFile>& out) {
		out.clear();
		uint64_t meta_base = 0;
		for (uint64_t o : boundaries_) {
			if (o > 0 && o < mount_) meta_base = std::max(meta_base, o);
		}
		size_t first = 0;
		while (first < blocks_.size() && blocks_[first].logical + blocks_[first].uncomp <= meta_base) ++first;
		if (first >= blocks_.size()) return false;
		uint64_t tail_base = blocks_[first].logical;
		uint64_t tail_len = mount_ - tail_base;
		if (tail_len > (1ull << 30)) return false;
		std::vector<uint8_t> tail(static_cast<size_t>(tail_len));
		if (!ReadAt(tail_base, tail.data(), tail.size())) return false;
		size_t sb_off = SIZE_MAX;
		for (size_t off = 0; off + 0x40 <= tail.size(); off += 0x10000) {
			uint32_t bs = NapsLe32(tail.data(), off + 0x20);
			uint64_t ndata = NapsLe64(tail.data(), off + 0x38);
			if (NapsLe64(tail.data(), off) == 2 && NapsLe64(tail.data(), off + 8) == PFS_FORMAT_MAGIC &&
					NapsLe64(tail.data(), off + 0x30) > 0 && bs != 0 && mount_ % bs == 0 && ndata == mount_ / bs) {
				sb_off = off;
				break;
			}
		}
		if (sb_off == SIZE_MAX) {
			LOGF("PKG: no inner superblock covering the NAPS mount size");
			return false;
		}
		const uint8_t* sb = tail.data() + sb_off;
		uint32_t block_size = NapsLe32(sb, 0x20);
		uint64_t count = NapsLe64(sb, 0x30);
		uint16_t mode = NapsLe16(sb, 0x1C);
		if (block_size == 0 || (block_size % 0x1000) != 0 || count == 0 || count > 1000000) return false;
		if ((mode & 0x13) != 0x10) {
			LOGF("PKG: inner PFS mode 0x%X is not the flat 0x10 layout", mode);
			return false;
		}
		struct InnerInode { uint16_t mode = 0; uint64_t size = 0; uint64_t logical = 0; };
		std::vector<InnerInode> inodes(static_cast<size_t>(count));
		size_t per_block = block_size / 0xA8;
		size_t table_off = sb_off + block_size;
		for (uint64_t i = 0; i < count; ++i) {
			size_t at = table_off + static_cast<size_t>(i / per_block) * block_size +
				static_cast<size_t>(i % per_block) * 0xA8;
			if (at + 0xA8 > tail.size()) return false;
			const uint8_t* rec = tail.data() + at;
			inodes[static_cast<size_t>(i)] = {NapsLe16(rec, 0), NapsLe64(rec, 8), NapsLe64(rec, 0x60)};
		}
		LOGF("PKG: inner tree has %llu inodes (block %u)", static_cast<unsigned long long>(count), block_size);

		struct Frame { uint32_t ino; std::string path; bool under; };
		std::vector<char> seen(inodes.size(), 0);
		std::vector<Frame> stack;
		stack.push_back({0, "", false});
		while (!stack.empty()) {
			Frame fr = stack.back();
			stack.pop_back();
			if (fr.ino >= inodes.size() || seen[fr.ino]) continue;
			seen[fr.ino] = 1;
			const InnerInode& dir = inodes[fr.ino];
			if ((dir.mode & 0xF000) != 0x4000 || dir.size == 0 || dir.size > (8ull << 20)) {
				LOGF("PKG: inner inode %u is not a readable directory", fr.ino);
				return false;
			}
			std::vector<uint8_t> bytes;
			if (dir.logical >= tail_base && dir.logical + dir.size <= tail_base + tail.size() &&
					dir.logical + dir.size >= dir.logical) {
				size_t start = static_cast<size_t>(dir.logical - tail_base);
				bytes.assign(tail.begin() + static_cast<std::ptrdiff_t>(start),
					tail.begin() + static_cast<std::ptrdiff_t>(start + static_cast<size_t>(dir.size)));
			} else {
				bytes.resize(static_cast<size_t>(dir.size));
				if (!ReadAt(dir.logical, bytes.data(), bytes.size())) return false;
			}
			std::vector<NapsDirent> entries;
			if (!NapsParseDirents(bytes.data(), bytes.size(), block_size, entries)) return false;
			for (const auto& e : entries) {
				if (e.name == "." || e.name == "..") continue;
				if (e.name.find_first_of("/\\:") != std::string::npos) {
					LOGF("PKG: inner file name %s contains a path separator", e.name.c_str());
					return false;
				}
				if (e.ino >= inodes.size()) {
					LOGF("PKG: %s: inner inode %u out of range", e.name.c_str(), e.ino);
					return false;
				}
				bool is_uroot = fr.path.empty() && e.name == "uroot";
				std::string child_path;
				if (is_uroot) child_path = "";
				else if (fr.path.empty()) child_path = e.name;
				else child_path = fr.path + "/" + e.name;
				if (e.kind == DIRENT_TYPE_DIRECTORY) {
					stack.push_back({e.ino, child_path, fr.under || is_uroot});
				} else if (e.kind == DIRENT_TYPE_FILE && fr.under) {
					const InnerInode& child = inodes[e.ino];
					if (child.logical > mount_ || child.size > mount_ - child.logical) {
						LOGF("PKG: %s runs past the inner image", child_path.c_str());
						return false;
					}
					out.push_back({child_path, child.logical, child.size});
				}
			}
		}
		if (out.empty()) {
			LOGF("PKG: inner tree has no files under uroot");
			return false;
		}
		return true;
	}

	bool CopyFile(const NapsInnerFile& file, const std::string& dest_path) {
		std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
		if (!out) return false;
		uint64_t pos = file.logical;
		uint64_t end = file.logical + file.size;
		while (pos < end) {
			size_t idx = FindBlockIndex(pos);
			if (idx == SIZE_MAX || !DecodeBlock(idx)) return false;
			const NapsUBlock& b = blocks_[idx];
			size_t within = static_cast<size_t>(pos - b.logical);
			size_t n = static_cast<size_t>(std::min<uint64_t>(b.uncomp - within, end - pos));
			out.write(reinterpret_cast<const char*>(cache_decoded_.data() + within), static_cast<std::streamsize>(n));
			if (!out) return false;
			pos += n;
		}
		out.close();
		return static_cast<bool>(out);
	}

	uint64_t Mount() const { return mount_; }

private:
	size_t FindBlockIndex(uint64_t logical) const {
		size_t lo = 0, hi = blocks_.size();
		while (lo < hi) {
			size_t mid = lo + (hi - lo) / 2;
			if (blocks_[mid].logical + blocks_[mid].uncomp <= logical) lo = mid + 1; else hi = mid;
		}
		if (lo >= blocks_.size() || blocks_[lo].logical > logical) return SIZE_MAX;
		return lo;
	}

	bool DecodeBlock(size_t idx) {
		if (cache_idx_ == idx) return true;
		const NapsUBlock& b = blocks_[idx];
		cache_decoded_.assign(b.uncomp, 0);
		if (b.comp == 0) {
			// Sparse block reads as zeros.
		} else {
			std::vector<uint8_t> payload(b.comp);
			if (!outer_->ReadOuterAt(image_ino_, b.on_disk, payload.data(), payload.size())) return false;
			if (payload.size() == cache_decoded_.size()) {
				cache_decoded_ = payload;
			} else {
				KrakenStatus st = KrakenDecodeBlock(payload.data(), payload.size(), b.flags, b.even,
					cache_decoded_.data(), cache_decoded_.size());
				if (st != KrakenStatus::Ok) {
					LOGF("PKG: Kraken decode %s at logical 0x%llX (stored 0x%llX, %u -> %u bytes)",
						st == KrakenStatus::Unsupported ? "unsupported" : "malformed",
						static_cast<unsigned long long>(b.logical),
						static_cast<unsigned long long>(b.on_disk), b.comp, b.uncomp);
					return false;
				}
			}
		}
		cache_idx_ = idx;
		return true;
	}

	bool ReadAt(uint64_t logical, uint8_t* buf, size_t n) {
		size_t done = 0;
		while (done < n) {
			uint64_t pos = logical + done;
			size_t idx = FindBlockIndex(pos);
			if (idx == SIZE_MAX || !DecodeBlock(idx)) return false;
			const NapsUBlock& b = blocks_[idx];
			size_t within = static_cast<size_t>(pos - b.logical);
			size_t take = std::min(static_cast<size_t>(b.uncomp - within), n - done);
			std::memcpy(buf + done, cache_decoded_.data() + within, take);
			done += take;
		}
		return true;
	}

	NapsOuterPfs* outer_ = nullptr;
	uint32_t image_ino_ = 0;
	std::vector<NapsUBlock> blocks_;
	std::vector<uint64_t> boundaries_;
	uint64_t mount_ = 0;
	size_t stored_count_ = 0, kraken_count_ = 0, sparse_count_ = 0;
	size_t cache_idx_ = SIZE_MAX;
	std::vector<uint8_t> cache_decoded_;
};

// ---- CNT container sce_sys entries ----

struct NapsCntEntry {
	uint32_t id = 0;
	uint64_t off = 0;
	uint32_t size = 0;
	std::string name;
};

const char* NapsWellKnownName(uint32_t id) {
	switch (id) {
	case 0x0001: return "digests.bin";
	case 0x0010: return "entry_keys.bin";
	case 0x0020: return "image_key.bin";
	case 0x0080: return "general_digests.bin";
	case 0x0100: return "metas.bin";
	case 0x0200: return "entry_names.bin";
	case 0x0400: return "license.dat";
	case 0x0401: return "license.info";
	case 0x0402: return "nptitle.dat";
	case 0x040a: return "imagedigs.dat";
	case 0x1001: return "playgo-chunk.dat";
	case 0x1200: return "icon0.png";
	case 0x1220: return "pic0.png";
	case 0x1240: return "snd0.at9";
	case 0x1280: return "icon0.dds";
	case 0x12a0: return "pic0.dds";
	case 0x2000: return "param.json";
	case 0x2010: return "playgo-hash-table.dat";
	case 0x2011: return "playgo-ficm.dat";
	default: return "unnamed.bin";
	}
}

bool NapsPlainRelativePath(const std::string& p) {
	if (p.empty() || p.find('\\') != std::string::npos || p.find(':') != std::string::npos ||
			p.find('\0') != std::string::npos) {
		return false;
	}
	size_t start = 0;
	while (start <= p.size()) {
		size_t slash = p.find('/', start);
		std::string part = p.substr(start, slash == std::string::npos ? slash : slash - start);
		if (part.empty() || part == "." || part == "..") return false;
		if (slash == std::string::npos) break;
		start = slash + 1;
	}
	return true;
}

bool NapsParseCnt(std::ifstream& f, uint64_t cnt_off, std::vector<NapsCntEntry>& out) {
	out.clear();
	uint8_t hdr[0x80]{};
	if (!ReadAt(f, cnt_off, hdr, sizeof(hdr))) return false;
	if (std::memcmp(hdr, "\x7f" "CNT", 4) != 0) return false;
	uint32_t entry_count = NapsBe32(hdr, 16);
	uint32_t table_offset = NapsBe32(hdr, 24);
	uint64_t body_off = NapsBe64(hdr, 0x20);
	uint64_t body_size = NapsBe64(hdr, 0x28);
	if (entry_count == 0 || entry_count > 4096) return false;
	if (body_size > UINT64_MAX - body_off) return false;
	uint64_t cnt_size = body_off + body_size;
	uint64_t table_bytes = static_cast<uint64_t>(entry_count) * 0x20u;
	if (table_offset > cnt_size || table_bytes > cnt_size - table_offset) return false;
	std::vector<uint8_t> table(static_cast<size_t>(table_bytes));
	if (!ReadAt(f, cnt_off + table_offset, table.data(), table.size())) return false;
	struct Raw { uint32_t id, name_off, flags, off, size; };
	std::vector<Raw> raws(entry_count);
	for (uint32_t i = 0; i < entry_count; ++i) {
		const uint8_t* rec = table.data() + static_cast<size_t>(i) * 0x20u;
		raws[i] = {NapsBe32(rec, 0), NapsBe32(rec, 4), NapsBe32(rec, 8), NapsBe32(rec, 16), NapsBe32(rec, 20)};
	}
	auto read_entry = [&](const Raw& e, std::vector<uint8_t>& dst) -> bool {
		if (e.off > cnt_size || e.size > cnt_size - e.off) return false;
		dst.resize(e.size);
		if (e.size == 0) return true;
		return ReadAt(f, cnt_off + e.off, dst.data(), dst.size());
	};
	std::vector<uint8_t> names;
	for (const auto& e : raws) {
		if (e.id == 0x0200 && (e.flags & 0x80000000u) == 0) {
			if (!read_entry(e, names)) names.clear();
			break;
		}
	}
	for (const auto& e : raws) {
		if (e.size == 0) continue;
		if ((e.flags & 0x80000000u) != 0) continue;
		std::string name;
		if (e.name_off != 0 && e.name_off < names.size()) {
			for (size_t i = e.name_off; i < names.size() && names[i] != 0; ++i) name += static_cast<char>(names[i]);
		}
		if (name.empty()) name = NapsWellKnownName(e.id);
		size_t lead = 0;
		while (lead < name.size() && (name[lead] == '/' || name[lead] == '\\')) ++lead;
		name = name.substr(lead);
		const std::string prefix = "sce_sys/";
		if (name.rfind(prefix, 0) == 0) name = name.substr(prefix.size());
		if (name.empty() || (name == "unnamed.bin" && e.id != 0x040a)) continue;
		if (!NapsPlainRelativePath(name)) {
			LOGF("PKG: skipping CNT entry 0x%X with unsafe name %s", e.id, name.c_str());
			continue;
		}
		out.push_back({e.id, e.off, e.size, name});
	}
	return true;
}

// Only an unrecognized layout permits trying another extractor. Once recognized,
// an incomplete extraction must return zero even if some files were written.
std::optional<uint32_t> ExtractNapsFih(const std::string& pkg_path, const PkgParseResult& result,
		const std::string& output_dir) {
	LOGF("PKG: trying NAPS/FIH extraction for %s", result.content_id.c_str());
	std::filesystem::path game_out = std::filesystem::path(output_dir) / "pfs_files";
	std::error_code ec;
	std::filesystem::create_directories(game_out, ec);
	if (ec) {
		LOGF("PKG: failed to create output directory: %s", game_out.string().c_str());
		return 0;
	}
	std::ifstream f(pkg_path, std::ios::binary);
	if (!f) return 0;
	NapsOuterPfs outer;
	if (!outer.Open(f, result.pfs_segment_offset, result.pfs_segment_size, result.pfs_image_offset)) {
		LOGF("PKG: outer PFS open failed");
		return std::nullopt;
	}
	uint32_t naps_ino = 0, image_ino = 0;
	if (!outer.Find("naps_pkg_layout.dat", naps_ino) || !outer.Find("pfs_image.dat", image_ino)) {
		LOGF("PKG: outer PFS does not contain naps_pkg_layout.dat/pfs_image.dat");
		return std::nullopt;
	}
	LOGF("PKG: outer files pfs_image.dat=%llu bytes, naps_pkg_layout.dat=%llu bytes",
		static_cast<unsigned long long>(outer.InodeSize(image_ino)),
		static_cast<unsigned long long>(outer.InodeSize(naps_ino)));
	std::vector<uint8_t> blob;
	if (!outer.ReadAll(naps_ino, blob)) {
		LOGF("PKG: failed to read naps_pkg_layout.dat");
		return 0;
	}
	NapsInnerImage inner;
	if (!inner.Open(outer, image_ino, blob)) return 0;
	std::vector<NapsInnerFile> files;
	if (!inner.Files(files) || files.empty()) return 0;
	LOGF("PKG: inner image lists %zu file(s)", files.size());

	std::vector<NapsCntEntry> cnt_entries;
	bool have_cnt = false;
	if (result.metadata_offset != 0) {
		have_cnt = NapsParseCnt(f, result.metadata_offset, cnt_entries);
		if (!have_cnt) {
			LOGF("PKG: CNT container parse failed");
			return 0;
		}
	}

	uint64_t total_bytes = 0;
	for (const auto& file : files) total_bytes += file.size;
	if (have_cnt) {
		for (const auto& e : cnt_entries) total_bytes += e.size;
	}
	uint64_t total_files = files.size() + (have_cnt ? cnt_entries.size() : 0);
	::printf("\nKYTY_STAGE=extracting\n");
	::fflush(stdout);

	int max_files = -1;
	if (const char* env = std::getenv("KYTY_PKG_MAX_FILES")) {
		int v = std::atoi(env);
		if (v > 0) max_files = v;
	}

	uint32_t written = 0;
	uint64_t done_bytes = 0;
	auto progress = [&]() {
		::printf("\nKYTY_PROGRESS=%llu/%llu\n", static_cast<unsigned long long>(done_bytes),
			static_cast<unsigned long long>(total_bytes));
		::printf("KYTY_FILES=%u/%llu\n", written, static_cast<unsigned long long>(total_files));
		::fflush(stdout);
	};

	if (have_cnt) {
		for (const auto& e : cnt_entries) {
			std::filesystem::path dest = game_out / "sce_sys" / e.name;
			std::error_code dec;
			std::filesystem::create_directories(dest.parent_path(), dec);
			uint64_t copied = CarveCopy(f, result.metadata_offset + e.off, e.size, dest.string());
			if (!dec && copied == e.size) {
				++written;
				done_bytes += e.size;
				LOGF("PKG: CNT sce_sys/%s (%u bytes)", e.name.c_str(), e.size);
			} else {
				LOGF("PKG: CNT sce_sys/%s copy short (%llu/%u)", e.name.c_str(),
					static_cast<unsigned long long>(copied), e.size);
				return 0;
			}
			progress();
			if (max_files > 0 && written >= static_cast<uint32_t>(max_files)) return 0;
		}
	}

	for (const auto& file : files) {
		if (!NapsPlainRelativePath(file.path)) return 0;
		std::filesystem::path dest = game_out / file.path;
		std::error_code dec;
		std::filesystem::create_directories(dest.parent_path(), dec);
		if (dec || !inner.CopyFile(file, dest.string())) {
			LOGF("PKG: failed extracting %s", file.path.c_str());
			return 0;
		}
		++written;
		done_bytes += file.size;
		LOGF("PKG: extracted %s (%llu bytes)", file.path.c_str(),
			static_cast<unsigned long long>(file.size));
		progress();
		if (max_files > 0 && written >= static_cast<uint32_t>(max_files) && written < total_files) return 0;
	}
	LOGF("PKG: NAPS extraction complete, %u file(s) to %s", written, game_out.string().c_str());
	return written;
}

} // namespace

// ---- Extraction ----

uint32_t PkgParser::ExtractAll
(const PkgParseResult& result,
                                 const std::string& pkg_path,
                                 const std::string& output_dir) {
    if (!result.ok) {
        LOGF("PKG: cannot extract - parse failed: %s", result.error.c_str());
        return 0;
    }

    if (result.is_encrypted) {
        LOGF("PKG: cannot extract - body is encrypted (decryption not supported)");
        return 0;
    }

    if (!result.extraction_error.empty()) {
        LOGF("PKG: cannot extract - %s", result.extraction_error.c_str());
        return 0;
    }

    // PS5 finalized-image NAPS layout (plaintext-patched FIH with Kraken
    // inner image): walk outer PFS -> naps layout -> inner tree directly.
    if (result.is_finalized_image && result.is_plaintext_patched) {
        const auto n = ExtractNapsFih(pkg_path, result, output_dir);
        if (n.has_value()) return *n;
        LOGF("PKG: NAPS layout not recognized - trying existing paths");
    }

    // PS5 data-first / NAPS layout: shared superblock not at segment start
    // -> outer blob-dump path cannot work; use ExtractDataFirst directly.
    if (result.is_finalized_image && result.pfs_image_offset != result.pfs_segment_offset) {
        return ExtractDataFirst(pkg_path, result.pfs_segment_offset,
                                 result.pfs_segment_size, result.pfs_image_offset, output_dir);
    }

    // Every extraction path writes the game tree to <output_dir>/pfs_files so the
    // launcher always finds the same layout.
    const std::string game_out = (std::filesystem::path(output_dir) / "pfs_files").string();
    std::error_code   ec;
    std::filesystem::create_directories(game_out, ec);
    if (ec) {
        LOGF("PKG: failed to create output directory: %s", game_out.c_str());
        return 0;
    }

    // FIH package whose PFS superblock sits at the segment start: walk the segment.
    if (result.is_finalized_image) {
        const uint64_t seg_end = result.pfs_segment_offset + result.pfs_segment_size;
        const uint32_t n = ScanExtractImage(pkg_path, result.pfs_segment_offset, seg_end,
                                            result.pfs_image_offset, game_out);
        if (n > 0) return n;
        return ScanCarveGame(pkg_path, result.pfs_segment_offset, seg_end, output_dir);
    }

    if (result.body_size == 0) {
        LOGF("PKG: cannot extract - body is empty, nothing to extract");
        return 0;
    }

    std::ifstream f(pkg_path, std::ios::binary);
    if (!f) {
        LOGF("PKG: cannot open for extraction: %s", pkg_path.c_str());
        return 0;
    }

    // For non-FIH packages, try the PFS scan-based extractor directly on the body.
    // The body may contain a PFS image at body_offset + body_size (or somewhere
    // inside the body). We scan for the superblock magic and extract. PFS block
    // pointers are relative to the image's own superblock, so the image base is
    // the superblock offset, not the body offset.
    std::error_code size_ec;
    const uint64_t  file_size = std::filesystem::file_size(pkg_path, size_ec);
    uint64_t        pfs_offset = result.pfs_image_offset;
    if (pfs_offset == 0 && result.body_size > 0) {
        ScanImage dummy{};
        pfs_offset = ScanFindSuperblock(dummy, pkg_path,
                                         result.body_offset,
                                         result.body_offset + result.body_size);
    }

    if (pfs_offset != 0 && pfs_offset != UINT64_MAX && !size_ec) {
        const uint32_t n = ScanExtractImage(pkg_path, pfs_offset, file_size,
                                             pfs_offset, game_out);
        if (n > 0) return n;
    }

    // Fallback: carve game content by signature
    LOGF("PKG: PFS scan extraction failed or no superblock found - trying content carving");
    const uint64_t carve_start = result.body_offset;
    const uint64_t carve_end = result.body_offset + result.body_size;
    return ScanCarveGame(pkg_path, carve_start, carve_end, output_dir);
}

} // namespace Libs::Firmware

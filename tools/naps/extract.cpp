// SPDX-License-Identifier: GPL-3.0-or-later
// C++ adaptation of awake-devel/pkg-to-anyps5. See NOTICE.md for credits.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {
constexpr uint64_t PFS_FORMAT_MAGIC = 20130315;
constexpr unsigned PFS_MODE_SIGNED = 1, PFS_MODE_64BIT_INODES = 2, PFS_MODE_ENCRYPTED = 4;
constexpr unsigned DIRENT_TYPE_FILE = 2, DIRENT_TYPE_DIRECTORY = 3;
struct Layout {
    uint64_t pfs_segment_offset, pfs_segment_size, pfs_image_offset, metadata_offset;
};
#define LOGF(...) do { std::printf(__VA_ARGS__); std::putchar('\n'); } while (false)

uint64_t ReadLe64(const uint8_t* p) {
    uint64_t word = 0;
    std::memcpy(&word, p, sizeof(word));
    return word; // x86-64 and little-endian ARM64
}
bool ReadAt(std::ifstream& input, uint64_t position, void* dest, size_t size) {
    input.clear();
    return bool(input.seekg(position).read(reinterpret_cast<char*>(dest), size));
}
uint64_t CarveCopy(std::ifstream& input, uint64_t position, uint64_t size, const std::string& name) {
    std::ofstream output(name, std::ios::binary);
    std::vector<char> buffer(65536);
    uint64_t done = 0;
    while (done < size) {
        auto len = std::min<uint64_t>(size - done, buffer.size());
        if (!ReadAt(input, position + done, buffer.data(), len) || !output.write(buffer.data(), len)) return done;
        done += len;
    }
    output.close();
    return output ? done : 0;
}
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
std::optional<uint32_t> ExtractNapsFih(const std::string& pkg_path, const Layout& result,
		const std::string& output_dir) {
	LOGF("PKG: trying NAPS/FIH extraction");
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


int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "Usage: naps_extract INPUT.pkg NEW_OUTPUT_DIRECTORY\n");
        return 2;
    }
    std::error_code ec;
    const auto length = std::filesystem::file_size(argv[1], ec);
    if (ec || std::filesystem::exists(std::filesystem::path(argv[2]) / "pfs_files", ec) || ec) return 3;
    std::ifstream package(argv[1], std::ios::binary);
    uint8_t header[96]{};
    if (!ReadAt(package, 0, header, sizeof(header)) || std::memcmp(header, "\x7f" "FIH", 4)) return 2;
    Layout layout{NapsLe64(header, 16), NapsLe64(header, 24), NapsLe64(header, 32), NapsLe64(header, 88)};
    const auto base = layout.pfs_segment_offset;
    if (!layout.pfs_image_offset) layout.pfs_image_offset = base;
    if (base < 65536 || base > length || layout.pfs_segment_size > length - base ||
        layout.pfs_segment_size < 0x380 || layout.pfs_image_offset < base ||
        layout.pfs_image_offset - base > layout.pfs_segment_size - 0x380 ||
        layout.metadata_offset < base + layout.pfs_segment_size || layout.metadata_offset >= length) return 3;
    char marker[16];
    if (!ReadAt(package, layout.pfs_image_offset + 0x370, marker, sizeof(marker)) ||
        std::memcmp(marker, "PPRPLAIN-NOAUTH!", 16)) return 2;
    const auto count = ExtractNapsFih(argv[1], layout, argv[2]);
    return !count ? 2 : *count ? 0 : 3;
}

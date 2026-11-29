// A small DEFLATE / zlib decompressor (RFC 1950/1951). Canonical Huffman decoding a bit at a
// time over count/symbol tables, as in zlib's "puff" reference decoder - plenty for the few
// textures a player swap reads.

#include "inflate.h"

#include <cstring>

namespace {

struct Bits {
  const uint8_t* p;
  size_t n, at = 0;
  uint32_t buf = 0;
  int cnt = 0;
  bool bad = false;
  int Need(int k) {
    uint32_t v = buf;
    while (cnt < k) {
      if (at >= n) { bad = true; return 0; }
      v |= uint32_t(p[at++]) << cnt;
      cnt += 8;
    }
    buf = v >> k;
    cnt -= k;
    return int(v & ((1u << k) - 1));
  }
};

struct Huff {
  short count[16];
  short symbol[288];
};

int Decode(Bits& s, const Huff& h) {
  int code = 0, first = 0, index = 0;
  for (int len = 1; len < 16; ++len) {
    code |= s.Need(1);
    if (s.bad) return -1;
    const int c = h.count[len];
    if (code - c < first) return h.symbol[index + (code - first)];
    index += c;
    first += c;
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

bool Build(Huff& h, const short* lengths, int n) {
  std::memset(h.count, 0, sizeof(h.count));
  for (int i = 0; i < n; ++i) h.count[lengths[i]]++;
  if (h.count[0] == n) return true;
  int left = 1;
  for (int len = 1; len < 16; ++len) {
    left <<= 1;
    left -= h.count[len];
    if (left < 0) return false;
  }
  short offs[16];
  offs[1] = 0;
  for (int len = 1; len < 15; ++len) offs[len + 1] = short(offs[len] + h.count[len]);
  for (int i = 0; i < n; ++i)
    if (lengths[i]) h.symbol[offs[lengths[i]]++] = short(i);
  return true;
}

const short kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                            35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const short kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                             3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const short kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                             193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                             6145, 8193, 12289, 16385, 24577};
const short kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                              6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool Codes(Bits& s, std::vector<uint8_t>& out, const Huff& lit, const Huff& dist) {
  for (;;) {
    int sym = Decode(s, lit);
    if (sym < 0) return false;
    if (sym < 256) {
      out.push_back(uint8_t(sym));
    } else if (sym == 256) {
      return true;
    } else {
      sym -= 257;
      if (sym >= 29) return false;
      const int len = kLenBase[sym] + s.Need(kLenExtra[sym]);
      const int ds = Decode(s, dist);
      if (ds < 0 || ds >= 30) return false;
      const size_t d = size_t(kDistBase[ds]) + size_t(s.Need(kDistExtra[ds]));
      if (s.bad || d > out.size()) return false;
      const size_t from = out.size() - d;
      for (int i = 0; i < len; ++i) out.push_back(out[from + size_t(i)]);
    }
  }
}

bool Fixed(Bits& s, std::vector<uint8_t>& out) {
  static Huff lit, dist;
  static bool made = false;
  if (!made) {
    short l[288];
    int i = 0;
    for (; i < 144; ++i) l[i] = 8;
    for (; i < 256; ++i) l[i] = 9;
    for (; i < 280; ++i) l[i] = 7;
    for (; i < 288; ++i) l[i] = 8;
    Build(lit, l, 288);
    for (i = 0; i < 30; ++i) l[i] = 5;
    Build(dist, l, 30);
    made = true;
  }
  return Codes(s, out, lit, dist);
}

bool Dynamic(Bits& s, std::vector<uint8_t>& out) {
  static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  const int nlen = s.Need(5) + 257, ndist = s.Need(5) + 1, ncode = s.Need(4) + 4;
  if (s.bad || nlen > 286 || ndist > 30) return false;
  short lengths[320] = {};
  for (int i = 0; i < ncode; ++i) lengths[order[i]] = short(s.Need(3));
  Huff lencode, lit, dist;
  if (!Build(lencode, lengths, 19)) return false;
  int i = 0;
  while (i < nlen + ndist) {
    int sym = Decode(s, lencode);
    if (sym < 0) return false;
    if (sym < 16) {
      lengths[i++] = short(sym);
    } else {
      short len = 0;
      int rep;
      if (sym == 16) {
        if (i == 0) return false;
        len = lengths[i - 1];
        rep = 3 + s.Need(2);
      } else if (sym == 17) {
        rep = 3 + s.Need(3);
      } else {
        rep = 11 + s.Need(7);
      }
      if (i + rep > nlen + ndist) return false;
      while (rep--) lengths[i++] = len;
    }
  }
  if (lengths[256] == 0) return false;
  if (!Build(lit, lengths, nlen) || !Build(dist, lengths + nlen, ndist)) return false;
  return Codes(s, out, lit, dist);
}

}  // namespace

bool NbaInflate(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out) {
  size_t start = 0;
  if (in_size >= 2 && (in[0] & 0x0F) == 8 && ((in[0] << 8) | in[1]) % 31 == 0) start = 2;   // zlib header
  Bits s{in + start, in_size - start};
  int last;
  do {
    last = s.Need(1);
    const int type = s.Need(2);
    if (s.bad) return false;
    bool ok;
    if (type == 0) {   // stored
      s.buf = 0;
      s.cnt = 0;
      if (s.at + 4 > s.n) return false;
      const unsigned len = s.p[s.at] | (s.p[s.at + 1] << 8);
      s.at += 4;
      if (s.at + len > s.n) return false;
      out.insert(out.end(), s.p + s.at, s.p + s.at + len);
      s.at += len;
      ok = true;
    } else if (type == 1) {
      ok = Fixed(s, out);
    } else if (type == 2) {
      ok = Dynamic(s, out);
    } else {
      return false;
    }
    if (!ok) return false;
  } while (!last);
  return true;
}

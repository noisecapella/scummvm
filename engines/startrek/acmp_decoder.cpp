/* ScummVM - Graphic Adventure Engine
 *
 * C++ port of the ACMP decoder. See acmp_decoder.h and the reference at
 * re/acmp_ref/acmp_reference.py. The logic below is a line-for-line port of the
 * Python `Fwd` (forward decoder), `decode_block`, `decode_clip` and the FIR
 * upsampler. It is verified byte-exact against the reference.
 */

// std headers MUST come before the ScummVM headers: common/forbidden.h defines
// FILE/rand macros that break <string>/<vector>/<cmath> if they are included after.
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "startrek/acmp_decoder.h"

namespace ACMP {

namespace {

constexpr int COUNT = 256;

const uint8_t kACMPTag[] = "Interplay ACMP Data";  // 19 bytes
const uint8_t kVOCTag[] = "Creative Voice File";  // 19 bytes

// Half-band interpolation kernel from InitFilter_ (11 taps), a Hamming-windowed
// sinc. Computed at runtime exactly as the reference does (FORMAT.md section 7):
//   coef[k>>1] = 0.5 * sin(k*pi/2) * (0.54 - 0.46*cos((k+21)*pi/21)) / (k*pi/2)
// for odd k in 1..21. This matches the Python reference bit-for-bit, which is what
// matters for byte-exact comparison against it.
void computeFIRTaps(double out[11]) {
	const double PI = 3.14159265358979323846;
	for (int idx = 0; idx < 11; idx++) {
		int k = 2 * idx + 1;  // k = 1,3,5,...,21
		double x = k * PI / 2.0;
		double win = 0.54 - 0.46 * std::cos((k + 21) * PI / 21.0);
		out[idx] = 0.5 * std::sin(x) * win / x;
	}
}

bool validHdr(uint8_t h) {
	return (h & 0x18) == 0 && (h & 0x1F) <= 6;
}

// Replicate Python's int(round(x)): round half to even (banker's rounding),
// so the FIR midpoints are byte-identical to the reference decoder.
static int pythonRoundHalfEven(double x) {
	// floor(x + 0.5) with tie-to-even correction.
	long f = (long)std::floor(x);
	double frac = x - f;
	if (frac > 0.5)
		return (int)(f + 1);
	if (frac < 0.5)
		return (int)f;
	// exact tie at 0.5: round to even
	return (int)((f & 1) ? (f + 1) : f);
}

// 2x upsample: keep originals, synthesise the in-between samples with the kernel.
// The kernel sums to ~0.5 per side, so it is applied to DC-centred samples and the
// 128 bias restored afterwards (exactly as CompBuf_ does).
std::vector<uint8_t> upsampleFIR(const std::vector<uint8_t> &x) {
	const int n = (int)x.size();
	std::vector<uint8_t> out;
	out.reserve(n * 2);
	for (int i = 0; i < n; i++) {
		out.push_back(x[i]);
		double acc = 0.0;
		static double taps[11];
		static bool tapsInit = false;
		if (!tapsInit) { computeFIRTaps(taps); tapsInit = true; }
		for (int m = 0; m < 11; m++) {
			int ai = (i - m >= 0) ? (i - m) : 0;
			int bi = (i + 1 + m < n) ? (i + 1 + m) : (n - 1);
			acc += taps[m] * ((x[ai] - 128) + (x[bi] - 128));
		}
		// Match Python's int(round(acc + 128.5)) exactly: round half to even.
		int val = pythonRoundHalfEven(acc + 128.5);
		if (val < 0) val = 0;
		if (val > 255) val = 255;
		out.push_back((uint8_t)val);
	}
	return out;
}

std::vector<uint8_t> upsampleHold(const std::vector<uint8_t> &x) {
	std::vector<uint8_t> out;
	out.reserve(x.size() * 2);
	for (uint8_t s : x) {
		out.push_back(s);
		out.push_back(s);
	}
	return out;
}

// ---------------------------------------------------------------------------
// Forward decoder: pulls bytes on demand, parses comma codes directly.
// A line-for-line port of the Python `Fwd` class.
// ---------------------------------------------------------------------------
class Fwd {
public:
	Fwd(const uint8_t *data, int hdrpos, int end)
		: _data(data), _END(end), _pos(hdrpos + 1),
		  _bitsT(0), _bitsD(0), _lf(-1), _toggle(0), _ov(-1),
		  _aheadT(0), _aheadD(0), _ovDone(false) {
	}

	int pos() const { return _pos; }

	// The per-sample payload records. For modes 1/2/3/4/6 these are (k, P) pairs
	// stored as two consecutive ints in _pay; for mode 5 they are triples
	// (tag, a, b) with tag = 0 for direct ("d") and 1 for escape ("e").
	// We store mode 5 separately to keep the two shapes clean.
	std::vector<std::pair<int, int>> payPairs;   // modes 1,2,3,4,6: (k, P)
	std::vector<std::array<int, 3>> payMode5;    // mode 5: {isEscape, a, b}

private:
	const uint8_t *_data;
	int _END, _pos;
	int _bitsT, _bitsD, _lf, _toggle, _ov;
	int _aheadT, _aheadD;
	bool _ovDone;
	std::vector<uint8_t> _tq, _dq;               // bit queues (FIFO, 0/1)
	std::vector<int> _owed;                      // planes emitted, not yet consumed (1=T,2=D)
	std::vector<int> _raTally;                   // positions of tally bytes pulled read-ahead

	bool take(int plane) {
		if (_pos >= _END)
			return false;  // EOF
		uint8_t b = _data[_pos];
		_pos++;
		if (plane == 1) {  // T
			for (int i = 0; i < 8; i++) _tq.push_back((b >> i) & 1);
			_aheadT++;
		} else if (plane == 2) {  // D
			for (int i = 0; i < 8; i++) _dq.push_back((b >> i) & 1);
			_aheadD++;
		}
		return true;
	}

	void inject(int plane, uint8_t b) {
		for (int i = 0; i < 8; i++) {
			uint8_t bit = (b >> i) & 1;
			if (plane == 1) _tq.push_back(bit); else _dq.push_back(bit);
		}
	}

	void needTally(int n) {
		while ((int)_tq.size() < n) {
			if (!_owed.empty()) {
				if (!take(_owed.front())) return;
				_owed.erase(_owed.begin());
			} else if (_ov >= 0 && !_ovDone) {
				inject(1, _data[_ov]);
				_ovDone = true;
			} else {
				if (!take(1)) return;
				_raTally.push_back(_pos - 1);
			}
		}
	}

	void needData(int n) {
		while ((int)_dq.size() < n) {
			if (!_owed.empty()) {
				if (!take(_owed.front())) return;
				_owed.erase(_owed.begin());
			} else if (_ov >= 0 && !_ovDone) {
				inject(2, _data[_ov]);
				_ovDone = true;
			} else {
				if (!take(2)) return;
			}
		}
	}

	// Parse ONE comma code from the tally stream. Returns n (0 on EOF).
	int readCode() {
		_toggle ^= 1;
		int term = (_toggle == 1) ? 0 : 1;
		int n = 0;
		while (true) {
			needTally(n + 1);
			if ((int)_tq.size() <= n)
				return 0;  // EOF mid-code
			uint8_t bit = _tq[n];
			n++;
			if (bit == term) break;
			if (n > 10) break;  // n capped at 10 by CountBits
		}
		_tq.erase(_tq.begin(), _tq.begin() + n);
		return n;
	}

	void emitted(int plane) {
		if (plane == 1) {
			if (_aheadT > 0) _aheadT--;
			else _owed.push_back(1);
		} else {
			if (_aheadD > 0) _aheadD--;
			else _owed.push_back(2);
		}
	}

	void drainTally() {
		while (_bitsT >= 8) { emitted(1); _bitsT -= 8; }
	}

	void drainData() {
		while (_bitsD >= 8) { emitted(2); _bitsD -= 8; }
	}

	void afterCountBits(int n) {
		_bitsT += n;
		if (_lf == 1 && _bitsT >= 8) {
			if (_ov >= 0) {
				if (!_ovDone) inject(1, _data[_ov]);
				_ov = -1; _ovDone = false;
			} else {
				emitted(1);
			}
			_bitsT -= 8;
			drainData();
			_lf = (_bitsD > 0) ? 0 : -1;
		}
		if (_lf != 0 || _ov >= 0)
			drainTally();
		if (_lf != 0 && _bitsT != 0)
			_lf = 1;
	}

	void putBits(int n) {
		if (_lf == 1 && _ov < 0 && _bitsD + n > 32) {
			if (!_raTally.empty()) {
				_ov = _raTally.front(); _raTally.erase(_raTally.begin());
				_ovDone = true;
			} else {
				_ov = _pos; _ovDone = false;
				take(0);  // the "X" byte: consume a file byte, no plane
			}
			drainData();
		}
		_bitsD += n;
		if (_lf == 0 && _bitsD >= 8) {
			if (_ov >= 0) {
				if (!_ovDone) inject(2, _data[_ov]);
				_ov = -1; _ovDone = false;
			} else {
				emitted(2);
			}
			_bitsD -= 8;
			drainTally();
			_lf = (_bitsT > 0) ? 1 : -1;
		}
		if (!(_lf == 1 && _ov < 0))
			drainData();
		if (_lf != 1 && _bitsD != 0)
			_lf = 0;
	}

	// Consume w data-plane bits (LSB-first) and run the packer bookkeeping.
	int readData(int w) {
		if (w <= 0) return 0;
		needData(w);
		if ((int)_dq.size() < w) return -1;  // EOF
		int v = 0;
		for (int i = 0; i < w; i++) v |= (int)_dq[i] << i;
		_dq.erase(_dq.begin(), _dq.begin() + w);
		putBits(w);
		return v;
	}

	// One comma code, plus CountBits' 6-bit escape when k >= 10.
	int readK() {
		int n = readCode();
		if (n == 0) return -1;
		afterCountBits(n);
		if (n >= 10) {
			int v = readData(6);
			if (v < 0) return -1;
			return v ? v : 64;
		}
		return n;
	}

public:
	// Consume exactly one sample's bits for `mode`. Returns false on EOF.
	bool step(int mode, int att) {
		if (mode == 1 || mode == 3 || mode == 4) {
			int k = readK();
			if (k < 0) return false;
			int w = (mode == 3) ? 3 : (mode == 4) ? 4 : (k <= 1 ? 0 : k - 1);
			int P = readData(w);
			if (P < 0) return false;
			payPairs.push_back({k, P});
			return true;
		}
		if (mode == 2) {
			int c = readData(4);
			if (c < 0) return false;
			int P = (c == 0) ? readData(8 - att) : 0;
			if (P < 0) return false;
			payPairs.push_back({c, P});
			return true;
		}
		if (mode == 5) {
			int c = readData(2);
			if (c < 0) return false;
			if (c != 2) {
				payMode5.push_back({0, c, 0});  // direct
				return true;
			}
			int t = readK();
			if (t < 0) return false;
			int P = readData(t + 1);
			if (P < 0) return false;
			payMode5.push_back({1, t, P});  // escape
			return true;
		}
		if (mode == 6) {
			int P = readData(8 - att);
			if (P < 0) return false;
			payPairs.push_back({0, P});
			return true;
		}
		if (mode == 0) {
			return true;  // whole-block constant, handled by caller
		}
		return false;
	}

	void flush() {
		if (_lf == 0) {
			putBits(7);
			while (_bitsT > 0) { emitted(1); _bitsT -= 8; }
		} else if (_lf == 1) {
			_toggle ^= 1;
			afterCountBits(7);
			while (_bitsD > 0) { emitted(2); _bitsD -= 8; }
		}
	}
};

// Decode one block. Returns samples in `out`, next position in `nextPos`.
// Returns false on error/EOF.
bool decodeBlock(const uint8_t *data, int pos, int end, int count,
                 std::vector<uint8_t> &out, int &nextPos,
                 int &mode, int &att, int &quiet) {
	if (pos >= end) return false;
	uint8_t h = data[pos];
	mode = h & 0x1F;
	att = (h >> 5) & 3;
	quiet = h >> 7;

	if (mode == 0) {
		if (pos + 1 >= end) return false;
		out.assign(1, data[pos + 1]);
		nextPos = pos + 2;
		return true;
	}

	int nc = quiet ? ((COUNT + 1) >> 1) : COUNT;
	Fwd fwd(data, pos, std::min(pos + 9000, end));

	int guard = 0;
	while (guard++ < nc * 4 + 64) {
		if (!fwd.step(mode, att))
			break;
		// We need nc samples worth of payload records.
		int have = (int)fwd.payPairs.size() + (int)fwd.payMode5.size();
		if (have >= nc) break;
	}
	fwd.flush();

	int have = (int)fwd.payPairs.size() + (int)fwd.payMode5.size();
	if (have < nc)
		return false;  // short block

	int pred = 0x80;
	out.clear();
	out.reserve(nc);

	if (mode == 6) {
		for (const auto &kp : fwd.payPairs) {
			int v = kp.second;
			int s = (v << att);
			if (s > 255) s = 255;
			out.push_back((uint8_t)s);
		}
		nextPos = fwd.pos();
		return true;
	}
	if (mode == 5) {
		for (const auto &rec : fwd.payMode5) {
			int v;
			if (rec[0] == 0) {  // direct
				int a = rec[1];
				v = (a == 0) ? 0 : (a == 1) ? 1 : -1;  // 2-bit signed: 0,1,3->-1
			} else {
				int b = rec[1] + 1;  // tally carried b-1
				int z = (1 << b) | rec[2];  // implicit MSB
				v = (z & 1) ? -(z >> 1) : (z >> 1);
			}
			pred = pred + (v << att);
			out.push_back((uint8_t)(pred & 0xFF));
		}
		nextPos = fwd.pos();
		return true;
	}
	for (const auto &kp : fwd.payPairs) {
		int k = kp.first, P = kp.second;
		int v;
		if (mode == 1) {
			if (k <= 1) {
				v = 0;
			} else {
				int b = k - 1;
				int z = (1 << b) | P;  // implicit MSB
				v = (z & 1) ? -(z >> 1) : (z >> 1);
			}
		} else if (mode == 3 || mode == 4) {
			int w = (mode == 3) ? 3 : 4;
			int z = (1 << w) * (k - 1) + P;
			v = (z & 1) ? -(z >> 1) : (z >> 1);
		} else if (mode == 2) {
			if (k != 0) {
				v = k - 8;  // 4-bit direct, biased +8
			} else {
				int w = 8 - att;  // escape: full value, sign-extended
				v = (P >= (1 << (w - 1))) ? (P - (1 << w)) : P;
			}
		} else {
			return false;
		}
		pred = pred + (v << att);
		out.push_back((uint8_t)(pred & 0xFF));
	}
	nextPos = fwd.pos();
	return true;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool ParseContainer(const uint8_t *data, size_t size, Common::Array<Clip> &clipsOut) {
	clipsOut.clear();
	if (size < 16) return false;
	if (memcmp(data, "VOCFILES", 8) != 0) return false;

	auto rd32 = [&](int off) {
		return (uint32_t)data[off] | ((uint32_t)data[off + 1] << 8) |
		       ((uint32_t)data[off + 2] << 16) | ((uint32_t)data[off + 3] << 24);
	};
	uint32_t paylen = rd32(8);
	uint32_t n = rd32(12);
	if ((uint64_t)paylen + 16ULL * n > size) return false;  // footer out of range

	const uint8_t *foot = data + paylen;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *r = foot + i * 16;
		Clip c;
		// name: 8 bytes, NUL-padded
		size_t len = 0;
		while (len < 8 && r[len] != 0) len++;
		c.name = Common::String((const char *)r, len);
		c.offset = (int32_t)(rd32((int)(r - data) + 8));
		c.size = (int32_t)(rd32((int)(r - data) + 12));
		clipsOut.push_back(c);
	}
	return true;
}

ClipHeader ReadClipHeader(const uint8_t *data, size_t size, const Clip &clip) {
	ClipHeader h{ClipKind::kUnknown, 0, 0};
	int off = clip.offset;
	if (off < 0 || off + 30 > (int)size) return h;
	if (memcmp(data + off, kACMPTag, 19) == 0) {
		h.kind = ClipKind::kACMP;
		auto rd32 = [&](int o) {
			return (uint32_t)data[o] | ((uint32_t)data[o + 1] << 8) |
			       ((uint32_t)data[o + 2] << 16) | ((uint32_t)data[o + 3] << 24);
		};
		h.rate = rd32(off + 20);
		h.samples = rd32(off + 26);
		return h;
	}
	if (memcmp(data + off, kVOCTag, 19) == 0) {
		h.kind = ClipKind::kVOC;
		return h;
	}
	return h;
}

Common::Array<uint8_t> DecodeClip(const uint8_t *payload, size_t size,
                                  int count, uint32_t maxSamples, const char *upsample) {
	std::vector<uint8_t> result;
	bool useFIR = (upsample == nullptr || strcmp(upsample, "fir") == 0);

	int pos = 0;
	while (pos < (int)size) {
		if (!validHdr(payload[pos]))
			break;
		std::vector<uint8_t> samples;
		int nextPos = 0, mode = 0, att = 0, quiet = 0;
		if (!decodeBlock(payload, pos, (int)size, count, samples, nextPos, mode, att, quiet))
			break;
		if (nextPos <= pos)
			break;

		if (mode == 0) {
			int n = quiet ? ((COUNT + 1) >> 1) : COUNT;
			samples.assign(n, samples[0]);
		}

		if (quiet) {
			std::vector<uint8_t> up = useFIR ? upsampleFIR(samples) : upsampleHold(samples);
			result.insert(result.end(), up.begin(), up.end());
		} else {
			result.insert(result.end(), samples.begin(), samples.end());
		}

		if (maxSamples && result.size() >= maxSamples)
			break;

		pos = nextPos;
	}

	if (maxSamples && result.size() > maxSamples)
		result.resize(maxSamples);

	Common::Array<uint8_t> out;
	out.resize(result.size());
	if (!result.empty())
		memcpy(out.data(), result.data(), result.size());
	return out;
}

} // namespace ACMP

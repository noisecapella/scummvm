/* stjr86vga.cpp -- VGA/S3 register file, transcribed from the oracle's hardware/.
 * See stjr86vga.h for the scope.  Every case below names the DOSBox function it
 * comes from; where DOSBox only updates vga.config (drawing state) the case is
 * omitted, because that state is not readable through a port. */
#include "stjr86vga.h"
#include <cmath>

namespace Startrek {

/* The state the oracle is in when a .COM program starts under plain DOS: DOSBox's
 * own boot-time text mode 3 (ints/int10_modes.cpp) plus SVGA_Setup_S3Trio
 * (machine=svga_s3), with the console cursor left wherever COMMAND.COM put it while
 * running AUTOEXEC.BAT.
 *
 * Every value below was READ FROM THE ORACLE - see run_vgaprobe.sh, whose phase 0-5
 * sweep dumps the whole readable register file before touching anything.  Do not
 * replace them with the values from a VGA BIOS table: DOSBox differs from real
 * hardware in several places (sequencer reset 00h, clocking 00h, map mask 03h,
 * memory mode 07h, misc 67h, attribute palette 06h -> 14h and 08h-0Fh -> 38h-3Fh,
 * overscan 00h, PEL panning 08h).
 *
 * Two registers depend on the console history rather than on the mode: CR0E/CR0F
 * (cursor location).  They are set for the probe/capture AUTOEXEC; if the AUTOEXEC
 * changes, only those two can drift and the probe will say so. */
void StjrVga::reset() {
	*this = StjrVga();
	misc = 0x67;                       // 3c2/3cc: colour IO, 28MHz clock, hi bank, sync polarity
	/* sequencer (3c4/3c5) */
	seqIndex = 0x02;
	seqReset = 0x00; seqClock = 0x00; seqMapMask = 0x03; seqCharMap = 0x00; seqMemMode = 0x07;
	/* graphics sequencer (3ce/3cf) */
	gfxIndex = 0x06;
	gfxMode = 0x10; gfxMisc = 0x0e; gfxDontCare = 0x0f; gfxBitMask = 0xff;
	/* CRTC (3d4/3d5): text mode 3, 200 lines; CR0E = cursor row 5 (console state) */
	static const uint8_t text3[0x19] = {
		0x5f,0x4f,0x50,0x82,0x55,0x81,0xbf,0x1f,0x00,0x4f,0x0d,0x0e,0x00,0x00,
		0x05,0x00,0x9c,0x8e,0x8f,0x28,0x1f,0x96,0xb9,0xa3,0xff };
	crtcIndex = 0x0f;
	for (int i = 0; i < 0x19; i++) crtc[i] = text3[i];
	crtcReadOnly = (crtc[0x11] & 0x80) != 0;   // CR11 = 8Eh -> read_only is set at boot!
	/* attribute controller (3c0/3c1); the enabled bit of 3c0 reads back as 20h */
	static const uint8_t apal[16] = {
		0x00,0x01,0x02,0x03,0x04,0x05,0x14,0x07,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f };
	for (int i = 0; i < 16; i++) attrPalette[i] = apal[i];
	attrIndex = 0x00; attrFlip = false; attrDisabled = 0x00;
	attrModeCtrl = 0x0c; attrOverscan = 0x00; attrPlaneEn = 0x0f; attrPelPan = 0x08;
	attrColorSel = 0x00;
	/* DAC (3c6-3c9): the palette download left the write index at 40h in write state */
	pelMask = 0xff; dacReadMode = false; dacReadIndex = 0x00; dacWriteIndex = 0x40; pelIndex = 0;
	/* S3 Trio (SVGA_Setup_S3Trio) - readable through 3d4/3d5 indices above 18h */
	s3.reg31 = 0x05; s3.reg36 = 0x9a; s3.lock1 = 0x48; s3.lock2 = 0xa5; s3.reg3a = 0x05;
	s3.reg41 = 0x88; s3.reg52 = 0x80; s3.reg58 = 0x03; s3.reg6b = 0xc0; s3.laWindow = 0xc000;
	bankRead = 0; scanLen = 0x28; displayStart = 0;
}

/* Which CRTC port pair has handlers installed (vga_misc.cpp write_p3c2): misc bit 0
   set -> 3d4/3d5 (and 3da), clear -> 3b4/3b5 (and 3ba). */
static inline bool crtcIs3dx(uint8_t misc) { return (misc & 1) != 0; }

bool StjrVga::readHandler(uint16_t p) const {
	switch (p) {
	case 0x3c0: case 0x3c1: case 0x3c2: case 0x3ca: case 0x3cc:
	case 0x3c4: case 0x3c5: case 0x3c6: case 0x3c7: case 0x3c8: case 0x3c9:
	case 0x3ce: case 0x3cf:
		return true;
	case 0x3da: return crtcIs3dx(misc);        // write_p3c2 registers/frees it with 3d4/5
	case 0x3ba: return !crtcIs3dx(misc);       // the mono counterpart of 0x3da
	case 0x3d4: case 0x3d5: case 0x3b4: case 0x3b5:
		return crtcIs3dx(misc) ? (p == 0x3d4 || p == 0x3d5) : (p == 0x3b4 || p == 0x3b5);
	default:
		return false;
	}
}

/* the IO_RegisterWriteHandler calls: attr/misc/seq/gfx/dac always, the CRTC pair
   follows misc bit 0, and 0x3da has a read handler only */
bool StjrVga::writeHandler(uint16_t p) const {
	switch (p) {
	case 0x3c0: case 0x3c2: case 0x3c4: case 0x3c5: case 0x3c6: case 0x3c7:
	case 0x3c8: case 0x3c9: case 0x3ce: case 0x3cf:
		return true;
	case 0x3d4: case 0x3d5:
		return crtcIs3dx(misc);
	case 0x3b4: case 0x3b5:
		return !crtcIs3dx(misc);
	default:
		return false;   // 0x3da has a read handler only
	}
}

/* ---------------------------------------------------------------- reads */
uint8_t StjrVga::read(uint16_t p) {
	/* the mono CRTC pair is the same register file (vga_misc.cpp remaps it) */
	if (!crtcIs3dx(misc)) {
		if (p == 0x3b4) p = 0x3d4;
		if (p == 0x3b5) p = 0x3d5;
	}
	switch (p) {
	case 0x3c0: { uint8_t r = attrIndex & 0x1f; if (!(attrDisabled & 1)) r |= 0x20; return r; }
	case 0x3c1:
		if (attrIndex <= 0x0f) return attrPalette[attrIndex];
		switch (attrIndex) {
		case 0x10: return attrModeCtrl;
		case 0x11: return attrOverscan;
		case 0x12: return attrPlaneEn;
		case 0x13: return attrPelPan;
		case 0x14: return attrColorSel;
		default:   return 0x00;      // svga.read_p3c1 == 0 for the S3 card
		}
	case 0x3c2: {                            // read_p3c2: IS_VGA_ARCH -> 0x60
		/* The oracle sets bit 4 when (machine == MCH_VGA) || clock select 0 or 3.
		   machine=svga_s3 gives machine == MCH_VGA (dosbox.cpp:360), so bit 4 is set
		   whatever misc_output says - the probe confirms 3c2 reads 70h with misc 67h. */
		uint8_t r = 0x60 | 0x10;
		if (vretTriggered) r |= 0x80;
		return r;
	}
	case 0x3ca: return 0x00;                 // read_p3ca
	case 0x3cc: return misc;                 // read_p3cc
	case 0x3c4: return seqIndex;             // read_p3c4
	case 0x3c5:
		switch (seqIndex) {
		case 0: return seqReset;
		case 1: return seqClock;
		case 2: return seqMapMask;
		case 3: return seqCharMap;
		case 4: return seqMemMode;
		default: return s3ReadSeq(seqIndex);  // SVGA_S3_ReadSEQ
		}
	case 0x3c6: return pelMask;              // read_p3c6
	case 0x3c7: return dacReadMode ? 0x03 : 0x00;   // read_p3c7
	case 0x3c8: return dacWriteIndex;        // read_p3c8
	case 0x3c9: {                            // read_p3c9: R,G,B then index++
		uint8_t ret;
		switch (pelIndex) {
		case 0: ret = rgb[dacReadIndex][0]; pelIndex = 1; break;
		case 1: ret = rgb[dacReadIndex][1]; pelIndex = 2; break;
		default: ret = rgb[dacReadIndex][2]; dacReadIndex++; pelIndex = 0; break;
		}
		return ret;
	}
	case 0x3ce: return gfxIndex;             // read_p3ce
	case 0x3cf:
		switch (gfxIndex) {
		case 0: return gfxSetReset;
		case 1: return gfxEnSetReset;
		case 2: return gfxColorCmp;
		case 3: return gfxDataRot;
		case 4: return gfxReadMap;
		case 5: return gfxMode;
		case 6: return gfxMisc;
		case 7: return gfxDontCare;
		case 8: return gfxBitMask;
		default: return 0x00;                // svga.read_p3cf == 0 for the S3 card
		}
	case 0x3d4: return crtcIndex;            // read_p3d4
	case 0x3d5:
		if (crtcIndex <= 0x18) return crtc[crtcIndex];
		return s3ReadCrtc(crtcIndex);        // SVGA_S3_ReadCRTC
	case 0x3da:                            // vga_read_p3da: clears the attribute
		attrFlip = false;                    // flip-flop and returns the blanking bits
		return retraceStatus();
	case 0x3ba:                            // the same handler, mono side
		attrFlip = false;
		return retraceStatus();
	default: return 0xff;                    // IO_ReadDefault/IO_ReadBlocked
	}
}

/* ---------------------------------------------------------------- writes */
void StjrVga::write(uint16_t p, uint8_t val) {
	if (!crtcIs3dx(misc)) {
		if (p == 0x3b4) p = 0x3d4;
		if (p == 0x3b5) p = 0x3d5;
	}
	switch (p) {
	case 0x3c0:
		if (!attrFlip) {                          // write_p3c0, index phase
			attrIndex = val & 0x1f;
			attrFlip = true;
			if (val & 0x20) attrDisabled &= (uint8_t)~1;
			else attrDisabled |= 1;
		} else {                                  // data phase
			attrFlip = false;
			switch (attrIndex) {
			case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05:
			case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x0b:
			case 0x0c: case 0x0d: case 0x0e: case 0x0f:
				if (attrDisabled & 1) attrPalette[attrIndex] = val;   // VGA_ATTR_SetPalette
				break;
			case 0x10: attrModeCtrl = val; break;
			case 0x11: attrOverscan = val; break;
			case 0x12: attrPlaneEn  = val; break;
			case 0x13: attrPelPan   = val & 0x0f; break;
			case 0x14: attrColorSel = val; break;
			default: break;                       // svga.write_p3c0 == 0 for the S3 card
			}
		}
		return;
	case 0x3c2:                                    // write_p3c2: misc + CRTC remap
		misc = val;
		timingDirty = true;                        // bits 2-3 select the dot clock
		return;
	case 0x3c4: seqIndex = val; return;            // write_p3c4: no mask
	case 0x3c5:
		switch (seqIndex) {
		case 0: seqReset = val; break;
		case 1: seqClock = val;
			if (val & 0x20) attrDisabled |= 2; else attrDisabled &= (uint8_t)~2;
			break;
		case 2: seqMapMask = val & 0x0f; break;
		case 3: seqCharMap = val; break;
		case 4: seqMemMode = val; break;
		default: s3WriteSeq(seqIndex, val); break;
		}
		timingDirty = true;                        // bits 0/3 divide the dot clock
		return;
	case 0x3c6: pelMask = val; return;
	case 0x3c7:                                    // write_p3c7: read index
		dacReadIndex = val; pelIndex = 0; dacReadMode = true; dacWriteIndex = (uint8_t)(val + 1);
		return;
	case 0x3c8:                                    // write_p3c8: write index
		dacWriteIndex = val; pelIndex = 0; dacReadMode = false;
		return;
	case 0x3c9: {                                  // write_p3c9: R,G,B then index++
		val &= 0x3f;
		switch (pelIndex) {
		case 0: rgb[dacWriteIndex][0] = val; pelIndex = 1; break;
		case 1: rgb[dacWriteIndex][1] = val; pelIndex = 2; break;
		case 2: rgb[dacWriteIndex][2] = val; dacWriteIndex++; pelIndex = 0; break;
		default: break;
		}
		return;
	}
	case 0x3ce: gfxIndex = val & 0x0f; return;     // write_p3ce
	case 0x3cf:
		switch (gfxIndex) {
		case 0: gfxSetReset   = val & 0x0f; break;
		case 1: gfxEnSetReset = val & 0x0f; break;
		case 2: gfxColorCmp   = val & 0x0f; break;
		case 3: gfxDataRot    = val; break;
		case 4: gfxReadMap    = val & 0x03; break;
		case 5: gfxMode       = val; break;
		case 6: gfxMisc       = val; break;
		case 7: gfxDontCare   = val & 0x0f; break;
		case 8: gfxBitMask    = val; break;
		default: break;                            // svga.write_p3cf == 0 for the S3 card
		}
		return;
	case 0x3d4: crtcIndex = val; return;           // write_p3d4: no mask
	case 0x3d5:
		if (crtcIndex <= 0x18) {
			/* write_p3d5: indices 0x00-0x07 are dropped while read_only is set */
			if (crtcIndex <= 0x07 && crtcReadOnly) { /* dropped */ }
			else crtc[crtcIndex] = val;
			if (crtcIndex == 0x11) crtcReadOnly = (val & 0x80) != 0;
		} else s3WriteCrtc(crtcIndex, val);
		timingDirty = true;                        // the timing windows come from here
		return;
	default: return;      // no write handler installed (incl. 0x3da): the write is dropped
	}
}

/* ------------------------------------------------- frame timing (vga_draw.cpp) */
/* VGA_SetupDrawing()'s timing computation for a CRTC-programmed VGA (the only kind
 * this model can be in).  Units: milliseconds, exactly like vga.draw.delay. */
void StjrVga::computeTiming() {
	timingDirty = false;
	uint32_t htotal, hdend, hbstart, hbend, hrstart, hrend;
	uint32_t vtotal, vdend, vbstart, vbend, vrstart, vrend;
	htotal  = crtc[0x00];                       // horizontal_total
	hdend   = crtc[0x01];                       // horizontal_display_end
	hbend   = crtc[0x03] & 0x1f;                // end_horizontal_blanking
	hbstart = crtc[0x02];                       // start_horizontal_blanking
	hrstart = crtc[0x04];                       // start_horizontal_retrace
	vtotal  = crtc[0x06] | ((crtc[0x07] & 1) << 8);
	vdend   = crtc[0x12] | ((crtc[0x07] & 2) << 7);
	vbstart = crtc[0x15] | ((crtc[0x07] & 0x08) << 5);
	vrstart = crtc[0x10] | ((crtc[0x07] & 0x04) << 6);
	/* the extra bits DOSBox only honours on a VGA/SVGA card */
	htotal  |= (s3.exHorOvf & 0x1) << 8;
	htotal  += 3;
	hdend   |= (s3.exHorOvf & 0x2) << 7;
	hbend   |= (crtc[0x05] & 0x80) >> 2;
	hbstart |= (s3.exHorOvf & 0x4) << 6;
	hrstart |= (s3.exHorOvf & 0x10) << 4;
	vtotal  |= (crtc[0x07] & 0x20) << 4;
	vtotal  |= (s3.exVerOvf & 0x1) << 10;
	vdend   |= (crtc[0x07] & 0x40) << 3;
	vdend   |= (s3.exVerOvf & 0x2) << 9;
	vbstart |= (crtc[0x09] & 0x20) << 4;         // maximum_scan_line (DOSBox numbers it 09h)
	vbstart |= (s3.exVerOvf & 0x4) << 8;
	vrstart |= (crtc[0x07] & 0x80) << 2;
	vrstart |= (s3.exVerOvf & 0x10) << 6;
	vbend    = crtc[0x16] & 0x7f;
	htotal += 2; vtotal += 2; hdend += 1; vdend += 1; vbstart += 1;
	hbend = hbstart + ((hbend - hbstart) & 0x3f);
	hrend = (uint32_t)(crtc[0x05] & 0x1f);
	hrend = (hrend - hrstart) & 0x1f;
	hrend = hrend ? hrstart + hrend : hrstart + 0x1f + 1;
	vrend = (uint32_t)(crtc[0x11] & 0xf);
	vrend = (vrend - vrstart) & 0xf;
	vrend = vrend ? vrstart + vrend : vrstart + 0xf + 1;
	vbend = (vbend - vbstart) & 0x7f;
	vbend = vbend ? vbstart + vbend : vbstart + 0x7f + 1;
	vbend++;
	/* The dot clock: SVGA_S3_GetClock() - misc_output bits 2-3 select 25.175/28.322 MHz
	   (only values 2/3 would use the programmable PLL, which nothing here programs), and
	   PLL command bit 4 halves it. */
	uint32_t clock = (((misc >> 2) & 3) == 0) ? 25175000u : 28322000u;
	if (s3.pllCmd & 0x10) clock /= 2;
	if (seqClock & 1) clock /= 8; else clock /= 9;   // 8 or 9 dot clocks per character
	if (seqClock & 0x8) htotal *= 2;                 // pixel doubling
	if (!htotal || !vtotal) {
		htotalMs = hblkStartMs = hblkEndMs = vrStartMs = vrEndMs = vdEndMs = vtotalMs = 0.0;
		return;
	}
	htotalMs    = htotal * 1000.0 / clock;
	hblkStartMs = hbstart * 1000.0 / clock;
	hblkEndMs   = hbend * 1000.0 / clock;
	vrStartMs   = vrstart * htotalMs;
	vrEndMs     = vrend * htotalMs;
	vdEndMs     = vdend * htotalMs;
	vtotalMs    = 1000.0 / ((double)clock / ((double)vtotal * (double)htotal));
}

/* vga_read_p3da's bits, from the position inside the current frame. */
uint8_t StjrVga::retraceStatus() {
	if (timingDirty) computeTiming();
	if (!htotalMs || !vtotalMs) return 0x00;
	double t = hostMs - frameStart;
	t -= std::floor(t / vtotalMs) * vtotalMs;   // wrap into the current frame
	uint8_t ret = 0;
	if (t >= vrStartMs && t <= vrEndMs) ret |= 8;          // vertical sync / retrace
	if (t >= vdEndMs) ret |= 1;                            // vertical blanking
	else {
		double tl = std::fmod(t, htotalMs);
		if (tl >= hblkStartMs && tl <= hblkEndMs) ret |= 1; // horizontal blanking
	}
	return ret;
}

/* ------------------------------------------------- S3 fallbacks (vga_s3.cpp) */
uint8_t StjrVga::s3ReadSeq(uint8_t reg) {
	if (reg > 0x8 && s3.pllLock != 0x6) return reg < 0x1b ? 0 : reg;
	switch (reg) {
	case 0x08: return s3.pllLock;
	case 0x10: return (uint8_t)(s3.mclkN || (s3.mclkR << 5));
	case 0x11: return s3.mclkM;
	case 0x12: return (uint8_t)(s3.clk3N || (s3.clk3R << 5));
	case 0x13: return s3.clk3M;
	case 0x15: return s3.pllCmd;
	default:   return 0x00;
	}
}

void StjrVga::s3WriteSeq(uint8_t reg, uint8_t val) {
	if (reg > 0x8 && s3.pllLock != 0x6) return;
	switch (reg) {
	case 0x08: s3.pllLock = val; break;
	case 0x10: s3.mclkN = val & 0x1f; s3.mclkR = val >> 5; break;
	case 0x11: s3.mclkM = val & 0x7f; break;
	case 0x12: s3.clk3N = val & 0x1f; s3.clk3R = val >> 5; break;
	case 0x13: s3.clk3M = val & 0x7f; break;
	case 0x15: s3.pllCmd = val; break;      // + VGA_StartResize(): drawing only
	default: break;
	}
}

uint8_t StjrVga::s3ReadCrtc(uint8_t reg) {
	switch (reg) {
	case 0x24: case 0x26:
		return (uint8_t)(((attrDisabled & 1) ? 0x00 : 0x20) | (attrIndex & 0x1f));
	case 0x2d: return 0x88;         // chip ID (Trio64)
	case 0x2e: return 0x11;
	case 0x2f: return 0x00;
	case 0x30: return 0xe1;
	case 0x31: return s3.reg31;
	case 0x35: return (uint8_t)(s3.reg35 | (bankRead & 0xf));
	case 0x36: return s3.reg36;
	case 0x37: return 0x2b;
	case 0x38: return s3.lock1;
	case 0x39: return s3.lock2;
	case 0x3a: return s3.reg3a;
	case 0x40: return s3.reg40;
	case 0x41: return s3.reg41;
	case 0x42: return 0x0d;
	case 0x43: return (uint8_t)(s3.reg43 | ((scanLen >> 6) & 0x4));
	case 0x45: s3.hgcFStackPos = 0; s3.hgcBStackPos = 0;   // side effect, as in DOSBox
		return (uint8_t)(s3.hgcCurMode | 0xa0);
	case 0x46: return (uint8_t)(s3.hgcOriginX >> 8);
	case 0x47: return (uint8_t)(s3.hgcOriginX & 0xff);
	case 0x48: return (uint8_t)(s3.hgcOriginY >> 8);
	case 0x49: return (uint8_t)(s3.hgcOriginY & 0xff);
	case 0x4a: return s3.hgcForeStack[s3.hgcFStackPos < 3 ? s3.hgcFStackPos : 2];
	case 0x4b: return s3.hgcBackStack[s3.hgcBStackPos < 3 ? s3.hgcBStackPos : 2];
	case 0x50: return s3.reg50;
	case 0x51: return (uint8_t)(((displayStart >> 16) & 3) | ((bankRead & 0x30) >> 2) |
	                            ((scanLen & 0x300) >> 4) | s3.reg51);
	case 0x52: return s3.reg52;
	case 0x53: return s3.extMemCtrl;
	case 0x55: return s3.reg55;
	case 0x58: return s3.reg58;
	case 0x59: return (uint8_t)(s3.laWindow >> 8);
	case 0x5a: return (uint8_t)(s3.laWindow & 0xff);
	case 0x5d: return s3.exHorOvf;
	case 0x5e: return s3.exVerOvf;
	case 0x67: return s3.miscCtrl2;
	case 0x69: return (uint8_t)((displayStart & 0x1f0000) >> 16);
	case 0x6a: return (uint8_t)(bankRead & 0x7f);
	case 0x6b: return s3.reg6b;
	default:   return 0x00;
	}
}

void StjrVga::s3WriteCrtc(uint8_t reg, uint8_t val) {
	switch (reg) {
	case 0x31: s3.reg31 = val;
		displayStart = (displayStart & ~0x30000u) | ((uint32_t)(val & 0x30) << 12);
		break;
	case 0x35:
		if (s3.lock1 != 0x48) return;        // needed for the uvconfig detection
		s3.reg35 = val & 0xf0;
		if (((bankRead & 0xf) ^ (val & 0xf))) {
			bankRead &= 0xf0;
			bankRead |= val & 0xf;
		}
		break;
	case 0x38: s3.lock1 = val; break;
	case 0x39: s3.lock2 = val; break;
	case 0x3a: s3.reg3a = val; break;
	case 0x40: s3.reg40 = val; break;
	case 0x41: s3.reg41 = val; break;
	case 0x43: s3.reg43 = val & (uint8_t)~0x4;
		if (((val & 0x4) ^ (scanLen >> 6)) & 0x4) {
			scanLen &= 0xff;
			scanLen |= (uint32_t)(val & 0x4) << 6;
		}
		break;
	case 0x45: s3.hgcCurMode = val; break;
	case 0x46: s3.hgcOriginX = (uint16_t)((s3.hgcOriginX & 0x00ff) | (val << 8)); break;
	case 0x47: s3.hgcOriginX = (uint16_t)((s3.hgcOriginX & 0xff00) | val); break;
	case 0x48: s3.hgcOriginY = (uint16_t)((s3.hgcOriginY & 0x00ff) | (val << 8)); break;
	case 0x49: s3.hgcOriginY = (uint16_t)((s3.hgcOriginY & 0xff00) | val); break;
	case 0x4a: if (s3.hgcFStackPos > 2) s3.hgcFStackPos = 0;
		s3.hgcForeStack[s3.hgcFStackPos] = val; s3.hgcFStackPos++; break;
	case 0x4b: if (s3.hgcBStackPos > 2) s3.hgcBStackPos = 0;
		s3.hgcBackStack[s3.hgcBStackPos] = val; s3.hgcBStackPos++; break;
	case 0x50: s3.reg50 = val; break;
	case 0x51: s3.reg51 = val & 0xc0;
		displayStart = (displayStart & 0xF3FFFFu) | ((uint32_t)(val & 3) << 18);
		if ((bankRead & 0x30) ^ ((val & 0xc) << 2)) { bankRead &= 0xcf; bankRead |= (val & 0xc) << 2; }
		if (((val & 0x30) ^ (scanLen >> 4)) & 0x30) {
			scanLen &= 0xff; scanLen |= (uint32_t)(val & 0x30) << 4;
		}
		break;
	case 0x52: s3.reg52 = val; break;
	case 0x53: s3.extMemCtrl = val; break;   // MMIO mapping: live backend only
	case 0x55: s3.reg55 = val; break;
	case 0x58: s3.reg58 = val; break;
	case 0x59: s3.laWindow = (uint16_t)((s3.laWindow & 0x00ff) | (val << 8)); break;
	case 0x5a: s3.laWindow = (uint16_t)((s3.laWindow & 0xff00) | val); break;
	case 0x5d: s3.exHorOvf = val; break;
	case 0x5e: s3.exVerOvf = val; break;
	case 0x67: s3.miscCtrl2 = val; break;
	case 0x69: displayStart = (displayStart & 0xFF00FFFFu) | ((uint32_t)(val & 0x1f) << 16); break;
	case 0x6a: bankRead = val & 0x7f; break;
	case 0x6b: s3.reg6b = val; break;
	default: break;                          // not stored by DOSBox: reads stay 0
	}
}

} // namespace Startrek

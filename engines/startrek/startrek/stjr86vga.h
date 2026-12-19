#ifndef STJR86VGA_H
#define STJR86VGA_H
#include <cstdint>

namespace Startrek {

/* ------------------------------------------------------------------ VGA registers
 * The guest-visible VGA register file of the oracle: a transcription of
 *   hardware/vga_misc.cpp  (3c2/3cc/3ca)
 *   hardware/vga_attr.cpp  (3c0/3c1 + the 3da flip-flop reset)
 *   hardware/vga_seq.cpp   (3c4/3c5)
 *   hardware/vga_gfx.cpp   (3ce/3cf)
 *   hardware/vga_crtc.cpp  (3b4/3b5 or 3d4/3d5, chosen by misc bit 0)
 *   hardware/vga_dac.cpp   (3c6/3c7/3c8/3c9)
 * plus the S3 Trio fallbacks that machine=svga_s3 installs for indices the base
 * VGA handler leaves to svga.read_p3d5 / svga.write_p3d5 / svga._p3c5
 * (hardware/vga_s3.cpp: SVGA_S3_ReadCRTC/WriteCRTC/ReadSEQ/WriteSEQ).
 *
 * Only state that a port read can observe is kept.  The drawing, resize, DAC
 * output, hardware-cursor and MMIO paths are the live video backend's job and are
 * deliberately not modelled here (see STJR_NOTES.md, P3-full/P6).
 *
 * Semantics follow DOSBox, not Intel datasheets: e.g. reading 3c0 does NOT clear
 * the attribute flip-flop (only a 3da read does), index 3cf masks differ per
 * register, and CRTC indices > 0x18 never touch the base-VGA registers.
 */
struct StjrVga {
	/* --- attribute controller --- */
	uint8_t attrIndex = 0;        // vga.attr.index
	bool    attrFlip = false;     // vga.internal.attrindex
	uint8_t attrDisabled = 0;     // vga.attr.disabled (bit0 = output disabled, bit1 = vblank)
	uint8_t attrPalette[16] = {0};
	uint8_t attrModeCtrl = 0, attrOverscan = 0, attrPlaneEn = 0, attrPelPan = 0, attrColorSel = 0;
	/* --- sequencer --- */
	uint8_t seqIndex = 0, seqReset = 0, seqClock = 0, seqMapMask = 0, seqCharMap = 0, seqMemMode = 0;
	/* --- graphics sequencer --- */
	uint8_t gfxIndex = 0, gfxSetReset = 0, gfxEnSetReset = 0, gfxColorCmp = 0, gfxDataRot = 0,
	        gfxReadMap = 0, gfxMode = 0, gfxMisc = 0, gfxDontCare = 0, gfxBitMask = 0;
	/* --- CRT controller --- */
	uint8_t crtcIndex = 0, crtc[0x19] = {0};
	bool    crtcReadOnly = false; // crtc(read_only), from CR11 bit 7
	/* --- DAC --- */
	uint8_t pelMask = 0xff;
	bool    dacReadMode = true;   // vga.dac.drawMode/read mode: read_p3c7 returns 0x03 when set
	uint8_t dacReadIndex = 0, dacWriteIndex = 0, pelIndex = 0;
	uint8_t rgb[256][3] = {{0},{0}};   // 6-bit components as written (val & 0x3f)
	/* --- misc --- */
	uint8_t misc = 0;             // vga.misc_output
	bool    vretTriggered = false;   // vga.status.vret (3c2 bit 7)

	/* --- S3 Trio extension state (only the parts a read can see) --- */
	struct S3 {
		uint8_t reg31 = 0, reg35 = 0, reg36 = 0, reg3a = 0, reg40 = 0, reg41 = 0, reg43 = 0;
		uint8_t reg50 = 0, reg51 = 0, reg52 = 0, reg55 = 0, reg58 = 0, reg6b = 0;
		uint8_t lock1 = 0, lock2 = 0, extMemCtrl = 0, miscCtrl2 = 0;
		uint8_t exHorOvf = 0, exVerOvf = 0;
		uint8_t pllLock = 0, pllCmd = 0;
		uint8_t mclkN = 0, mclkR = 0, mclkM = 0, clk3N = 0, clk3R = 0, clk3M = 0;
		uint8_t hgcCurMode = 0, hgcForeStack[3] = {0,0,0}, hgcBackStack[3] = {0,0,0};
		uint8_t hgcFStackPos = 0, hgcBStackPos = 0;
		uint16_t hgcOriginX = 0, hgcOriginY = 0;
		uint16_t laWindow = 0;
	} s3;
	/* vga.svga.bank_read / vga.config.scan_len / vga.config.display_start are shared
	   between the S3 registers and the memory handlers; only their read-visible bits
	   are tracked here. */
	uint32_t bankRead = 0, scanLen = 0, displayStart = 0;

	void reset();                       // the state DOSBox is in when a .COM starts
	bool readHandler(uint16_t p) const;
	bool writeHandler(uint16_t p) const;
	uint8_t read(uint16_t p);           // only for ports with a handler
	void    write(uint16_t p, uint8_t val);

	/* --- frame timing: the 0x3da / 0x3ba status bits -------------------
	 * vga_read_p3da() derives its bits from PIC_FullIndex() - vga.draw.delay.framestart,
	 * i.e. from the emulated wall-clock position inside the frame, and the windows come
	 * from the CRTC/sequencer/misc registers (vga_draw.cpp).  The golden captures cannot
	 * pin this down (which is why 0x3da is excluded from the port check), so it is only
	 * used on the live path: the backend drives the clock with setHostMs() (emulated
	 * milliseconds) and beginFrame() at every vertical retrace.  With hostMs left at 0 -
	 * as in replay and in the probes - 3da/3ba simply read 0x00. */
	double hostMs = 0.0;              // emulated milliseconds, from the backend
	double frameStart = 0.0;          // vga.draw.delay.framestart
	double htotalMs = 0.0, hblkStartMs = 0.0, hblkEndMs = 0.0;
	double vrStartMs = 0.0, vrEndMs = 0.0, vdEndMs = 0.0, vtotalMs = 0.0;
	bool   timingDirty = true;        // a CRTC/sequencer/misc write happened
	void setHostMs(double ms) { hostMs = ms; }
	void beginFrame(double ms) { frameStart = ms; hostMs = ms; }
	void computeTiming();             // VGA_SetupDrawing's timing computation
	uint8_t retraceStatus();          // the 3da/3ba bits, timing recomputed if needed
	void    retraceRead() { attrFlip = false; }   // 0x3da read clears the attr flip-flop

private:
	uint8_t s3ReadSeq(uint8_t reg);
	void    s3WriteSeq(uint8_t reg, uint8_t val);
	uint8_t s3ReadCrtc(uint8_t reg);
	void    s3WriteCrtc(uint8_t reg, uint8_t val);
};

} // namespace Startrek
#endif

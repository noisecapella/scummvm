// stjr86kern.h — a DOSBox-semantics DOS kernel for the STJR-in-ScummVM 8086 core.
//
// This is Option B's "machine layer": the platform calls TREKJR.EXE makes are
// computed by this kernel instead of being replayed from a reference trace.
// Semantics (including undocumented side effects such as AH=43 also returning the
// attribute in AX, or IOCTL AH=00 defaulting a file's drive to C:) are ported
// from DOSBox 0.74-3 sources: src/dos/dos.cpp, dos_memory.cpp, dos_files.cpp,
// dos_ioctl.cpp, dos_devices.cpp.  DOSBox is the oracle (see STJR_NOTES.md).
//
// All kernel state that the guest can observe lives in guest RAM (MCB chain,
// IVT, PSP, DTA); private host-side state is only the file table.
#ifndef STARTREK_STJR86KERN_H
#define STARTREK_STJR86KERN_H

#include "stjr86.h"
#include "stjr86vga.h"
#include "stjr86kbd.h"
#include "stjr86pit.h"
#include <cstdio>
#include <string>
#include <vector>
#include <set>
#include <map>
#include <cstring>

namespace Startrek {

// ---------------------------------------------------------------------------
// ISO 9660 CD-ROM drive (D:), mirroring DOSBox src/dos/drive_iso.cpp (isoDrive).
// The oracle mounts it with `imgmount D STJR1.dat -t iso -fs iso`.
// ---------------------------------------------------------------------------
#define STJR_ISO_FRAMESIZE           2048
#define STJR_ISO_FIRST_VD            16
#define STJR_ISO_MAX_FILENAME_LENGTH 37
#define STJR_ISO_MAXPATHNAME         256
#define STJR_ISO_MAX_HASH_TABLE_SIZE 100
#define STJR_ISO_MAX_OPENDIRS        2048   // dos_system.h MAX_OPENDIRS
#define STJR_ISO_DIRECTORY           2       // isoDrive::IS_DIR(fileFlags)
#define STJR_ISO_HIDDEN              1       // isoDrive::IS_HIDDEN(fileFlags)

// drives.h isoDirEntry (GCC_ATTRIBUTE(packed) in DOSBox)
#pragma pack(push,1)
struct StjrIsoEntry {
	uint8_t  length;
	uint8_t  extAttrLength;
	uint32_t extentLocationL, extentLocationM;
	uint32_t dataLengthL, dataLengthM;
	uint8_t  dateYear, dateMonth, dateDay, timeHour, timeMin, timeSec, timeZone;
	uint8_t  fileFlags;
	uint8_t  fileUnitSize, interleaveGapSize;
	uint16_t volumeSeqNumberL, volumeSeqNumberM;
	uint8_t  fileIdentLength;
	uint8_t  ident[222];
};
#pragma pack(pop)

class StjrIso {
public:
	bool open(const char *path);                 // loadImage(): PVD at LBA 16 must be "CD001" v1
	void close();
	bool ready() const { return _dataCD; }
	const char *label() const { return _discLabel; }

	// isoDrive::lookup(): path uses '\\' separators (DOSBox strreplace()s them to '/')
	bool lookup(StjrIsoEntry *de, const std::string &path);
	// isoDrive directory iteration.  The iterator id round-trips through the DTA
	// (DOS_DTA::dirID at +13), which is guest RAM, so it is guest-visible.
	int  getDirIterator(const StjrIsoEntry *de);
	bool getNextDirEntry(int handle, StjrIsoEntry *de);
	void freeDirIterator(int handle);
	// isoDrive::FindFirst sets dirIterators[id].root = (*dir == 0); FindNext reads it back
	void setRootFlag(int it, bool r) { if (it >= 0 && it < STJR_ISO_MAX_OPENDIRS) _dirIterators[it].root = r; }
	bool rootFlag(int it) const { return (it >= 0 && it < STJR_ISO_MAX_OPENDIRS) ? _dirIterators[it].root : false; }
	bool iteratorValid(int it) const { return (it >= 0 && it < STJR_ISO_MAX_OPENDIRS) && _dirIterators[it].valid; }
	bool readSector(uint8_t *buf, uint32_t sector);
	// isoDrive::FileOpen/GetFileAttr/FileExists/FileStat helpers: returns the entry for a
	// file name (not a directory) when it exists.
	bool fileStat(const char *name, uint32_t *pos, uint32_t *size, uint16_t *date, uint16_t *time);
	// isoFile::Read(): clamp to the end of the file, then copy across 2048-byte sectors
	bool readBytes(uint32_t absPos, uint8_t *dst, uint32_t &n);
	bool getAttr(const char *name, uint16_t *attr);
	bool allocationInfo(uint16_t *bytesSector, uint8_t *sectCluster, uint16_t *total, uint16_t *freeCl) const;

private:
	int  readDirEntry(StjrIsoEntry *de, uint8_t *data);
	bool readCachedSector(uint8_t **buf, uint32_t sector);
	FILE  *_f = nullptr;
	bool   _dataCD = false;
	StjrIsoEntry _rootEntry{};
	char   _discLabel[32] = "";
	int    _nextFreeDirIterator = 0;
	struct DirIterator {   // zeroed by open(); never used before a successful load
		bool valid, root;
		uint32_t currentSector, endSector, pos;
	};
	DirIterator _dirIterators[STJR_ISO_MAX_OPENDIRS];
	struct HashEntry { bool valid; uint32_t sector; uint8_t data[STJR_ISO_FRAMESIZE]; };  // zeroed by open()
	HashEntry _sectorHash[STJR_ISO_MAX_HASH_TABLE_SIZE];
};

// A guest-side System File Table entry (DOSBox: FileBlock_Control).
struct StjrSft {
	bool     used = false;
	bool     iso = false;         // file lives on the ISO 9660 drive (isoFile: read-only)
	uint32_t isoBegin = 0;        // isoFile::fileBegin = extent * 2048
	FILE    *f = nullptr;
	uint16_t info = 0;        // DOSBox GetInformation(): 0x8000 = char device
	uint8_t  drive = 0xFF;    // 0xFF for devices/unknown -> IOCTL reports C:
	uint16_t attr = 0;
	uint16_t date = 0, time = 0;   // DOS_File::date/time (INT 21h AH=57)
	uint32_t offset = 0;      // read/write position (devices: byte counter)
	uint32_t size = 0;
	std::string hostPath;     // host file ("" for devices)
	std::string name;         // guest name as opened
};

class Stjr86Kernel {
public:
	void init(Stjr86Cpu *cpu, const char *rootDir);

	// P8 MZ loader: build a DOS boot state from scratch and load an MZ EXE
	// at its natural load segment, mirroring DOSBox's DOS_Execute. After this
	// returns true, the CPU is at the program's first instruction. See the
	// impl in stjr86kern.cpp for full details on the boot layout.
	//   exePath = host filesystem path to the EXE file (fopen-able)
	//   canonName = DOS-canonical path stored in env block (e.g. C:\TREK2\TREKJR.EXE)
	//   cmdtail = command tail string (max 127 chars, written at PSP+0x81)
	bool bootExe(Stjr86Cpu *cpu, const std::string &exePath,
	             const std::string &canonName,
	             const std::string &cmdtail = "", bool debug = false);
	bool lastBootOk() const { return _lastBootOk; }
	uint16_t psp() const { return _psp; }
	uint16_t env() const { return _env; }

	// Interrupt dispatch hook for Stjr86Cpu. Handles vectors whose IVT handler
	// lives in ROM/callback space (>= 0xC000, i.e. DOSBox's F000 callbacks).
	// Returns true if handled (the call is completed, including its IRET).
	bool interrupt(int vec, Stjr86Cpu &cpu);

	// Diagnostics
	uint64_t callCount(int vec) const;
	const std::map<uint32_t, uint64_t> &vecHist() const { return _vecHist; }
	const char *lastUnknown() const { return _lastUnknown; }

	// Platform services that are NOT modelled yet (INT 10h/16h/33h/67h..., or an
	// unimplemented INT 21h AH): DOSBox runs them as C++ callbacks, so the only
	// CPU-visible effect of executing the INT is returning from it with the caller's
	// flags.  A record-and-replay driver re-syncs the register state from the oracle
	// record at the service's return point; needsResync() tells it to do so.
	bool needsResync() const { return _resync; }
	void clearResync() { _resync = false; }
	uint64_t resyncCount() const { return _resyncs; }
	uint64_t irqCallbacks() const { return _irqCallbacks; }
	uint64_t vecCount(int vec, uint8_t ah) const;
	bool     terminated() const { return _terminated; }   // INT 21h AH=4Ch / INT 20h
	uint16_t exitCode() const { return _exitCode; }
	// the (vec | ah<<8) key of the most recent serviced call (resync accounting)
	uint32_t lastServiceKey() const { return _lastKey; }
	// modelled vectors/AH pairs (the rest resync)
	static bool modelled(int vec, uint8_t ah);

	// Console input injection (keycode queue), used by later phases.
	void pushKey(uint16_t scancode);   // queue a scancode for the 8042 (live path)
	StjrKbd &kbd() { return _kbd; }      // the 8042/BDA/INT16 keyboard model
	bool int16(Stjr86Cpu &cpu);              // INT 16h (see stjr86kern.cpp)

	// Host-side mouse input (live path).  Mirrors DOSBox src/ints/mouse.cpp
	// Mouse_CursorMoved() + Mouse_ButtonPressed()/Mouse_ButtonReleased(): motion
	// updates _mX/_mY (with sensitivity + mickeys) and the per-axis mickey
	// accumulators; buttons update _mButtons, the per-button last-position and
	// click-count arrays.  STJR polls INT 33h (function 03/05/06/0B) - it does
	// not install an INT 33h callback (function 0C), so we don't need to fire
	// IRQ12 / vec 74 here; the guest sees the state changes on its next poll.
	void hostMouseMotion(float xrel, float yrel);
	void hostMouseButton(int button, bool down);
	// Absolute pointer placement (guest pixel coords).  Used by hosts that track the
	// desktop cursor 1:1 so the in-game cursor lands exactly under the system pointer
	// (STJR reads its cursor position from INT 33h AX=03).  Accumulates the mickey
	// delta too, so AX=0B motion readers still observe the move.  Clamped to the
	// range the guest set via AX=07/08.
	void hostMouseAbsolute(float x, float y);
	// Map host screen coords (0..sw, 0..sh) proportionally into the guest's current
	// INT 33h range [mMinX..mMaxX]x[mMinY..mMaxY] and place the cursor there.  This is
	// correct whether the guest left the default 0..639 range or narrowed it to its
	// own screen width, so the in-game cursor tracks the desktop pointer 1:1.
	void hostMouseScreen(float sx, float sy, int sw, int sh);

	// Read accessors (used by tests/drivers; the live path uses hostMouse* to push).
	float    mX() const { return _mX; }
	float    mY() const { return _mY; }
	uint16_t mButtons() const { return _mButtons; }

	// I/O port model (P6): the devices DOSBox has installed handlers for in this
	// configuration, at the oracle's base addresses (SB16 0x220, MPU-401 0x330).
	// Any other port is *uninstalled* in DOSBox, which returns 0xff for reads
	// (IO_ReadDefault -> IO_ReadBlocked) and ignores writes.  `write` with val!=0xff
	// semantics: for reads the returned byte is the device's answer.
	uint8_t portRead(uint16_t port);
	void    portWrite(uint16_t port, uint8_t val);
	uint8_t portReadRaw(uint16_t port);   // untraced implementation (portRead wraps it)

	// --- STJR86_AUDIO_TRACE=/abs/path.txt (see stjr86kern.cpp) ----
	// Decoded timeline of audio-relevant I/O (8237 DMA, PIT, PPI 0x61, PIC,
	// SB16 0x220-0x22f, MPU-401) + SB DMA engine pseudo-events.
	static FILE *g_audioTrace;
	static bool  g_audioTraceTried;
	static int   g_audioTraceLines;
	static int   g_mpuTraceReads;         // MPU reads capped (GM probes poll >100k)
	static void  audioTraceInit();
	static bool  audioTraceable(uint16_t p);
	static const char *audioPortName(uint16_t p);
	static void  audioTraceLog(long tms, uint16_t port, uint8_t val, bool write);
	static void  audioTraceMsg(long tms, const char *fmt, ...);
	StjrVga &vga() { return _vga; }      // the guest-visible VGA register file
	// calibration knob for the SB self-test answer (see StjrSb::resetDelay)
	void    sbSetResetDelay(int d) { _sb.resetDelay = d < 0 ? 0 : d; }

	// ---- 8253/8254 PIT (stjr86pit) ----
	// The engine drives the PIT clock between instruction chunks:
	//   kern.pitTick(elapsedMs);  if (kern.pitIrqPending()) cpu.injectInterrupt(0x08);
	// A counter-0 OUT raises IRQ0 (INT 08h -> BIOS tick -> romTimerTick + IRET);
	// counter-2 OUT gates the PC speaker (port 0x61 bit 0 via setGate2).
	void pitTick(double ms) { _pit.tick(ms); }
	bool pitIrqPending() { return _pit.drainIrq0(); }
	StjrPit &pit() { return _pit; }

private:
	Stjr86Cpu *_cpu = nullptr;
	std::string _root;
	uint32_t _imgLin = 0;        // linear address of the loaded .EXE image (clobber watch)
	uint32_t _imgSize = 0;       // its size in bytes
	uint16_t _psp = 0x0192;      // current PSP segment (from the load)
	uint16_t _env = 0x0188;      // environment segment
	uint32_t _dta = 0x01920080;  // DTA as a DOSBox RealPt (packed seg:off, NOT linear)
	uint16_t _dataSeg = 0x0118;  // DOS data segment (0118 in the reference)
	uint16_t _searchId = 0;
	uint8_t  _drive = 2;         // current drive (C:)
	uint8_t  _errlevel = 0;
	uint16_t _exitCode = 0;
	bool     _terminated = false;
	char     _lastUnknown[64] = "";
	bool     _lastBootOk = false;
	uint64_t _calls[256] = {0};
	bool     _resync = false;
	uint32_t _lastKey = 0;
	uint64_t _resyncs = 0;
	uint32_t _seekFailDiag = 0;   // STJR86_STALL: one-shot dump limit for failed seeks
public:
	uint32_t seekFailDiagCount() const { return _seekFailDiag; }
private:
	std::map<uint32_t, uint64_t> _vecHist;

	// ---- EMS (LIM 4.0, ported from DOSBox src/ints/ems.cpp) --------------------
	// Guest-visible model: 1024 16K EMS pages, a 4-page frame at segment 0xE000,
	// and the page redirect table in the core (Stjr86Cpu::emsTarget).
	static const int   EMM_MAX_HANDLES = 200;
	static const int   EMM_MAX_PHYS    = 4;
	static const int   EMM_MAX_PAGES   = 1024;     // MEM_TotalPages()/4, memsize=16
	static const uint16_t NULL_HANDLE  = 0xffff;
	static const uint16_t NULL_PAGE    = 0xffff;
	static const uint32_t EMS_STORE_BASE = 0x100000;   // EMS backing store in the core's RAM
	struct EmsMap { uint16_t handle = NULL_HANDLE, page = NULL_PAGE; };
	struct EmsHandle {
		uint16_t pages = NULL_HANDLE;   // NULL_HANDLE = free slot
		uint16_t base  = 0;             // first EMS page index (our store is contiguous per handle)
		bool     saved = false;
		char     name[8] = {0};
		EmsMap   pm[EMM_MAX_PHYS];
	};
	EmsHandle _emsH[EMM_MAX_HANDLES];
	EmsMap    _emsMap[EMM_MAX_PHYS];
	EmsMap    _emsSegMap[0x40];
	bool      _emsInUse[EMM_MAX_PAGES] = {false};
	uint16_t  _emsFreePages = 948;      // DOSBox MEM_FreeTotal()/4 at this point in the boot
	bool emsInterrupt(Stjr86Cpu &cpu);
	uint8_t emmAllocate(uint16_t pages, uint16_t &dh, bool canZero);
	uint8_t emmReallocate(uint16_t handle, uint16_t &pages);
	uint8_t emmRelease(uint16_t handle);
	uint8_t emmMapPage(uint16_t phys, uint16_t handle, uint16_t log);
	uint8_t emmMapSegment(uint16_t segment, uint16_t handle, uint16_t log);
	uint8_t emmSavePageMap(uint16_t handle);
	uint8_t emmRestorePageMap(uint16_t handle);
	uint8_t emmRestoreMappingTable();
	uint8_t emmPagesForAllHandles(uint32_t table, uint16_t &handles);
	uint8_t emmNameSearch();
	uint8_t emmGetSetName();
	bool    emmOpenDevice(const std::string &name, uint16_t *handle);
	bool validHandle(uint16_t h) const { return h < EMM_MAX_HANDLES && _emsH[h].pages != NULL_HANDLE; }
	void    emsMap4k(int first4k, uint32_t target);   // target = 0xFFFFFFFF to unmap
	int     emmAllocRuns(uint16_t pages);             // lowest free run, or -1
	void    emmFreeRun(uint16_t base, uint16_t pages);   // (vec | ah<<8) -> calls

	StjrSft _sft[32];
	int16_t _handle[32];         // guest handle -> sft index

	// ---- helpers ----
	uint16_t seg(uint16 id) const;
	uint32_t segOff(uint16 s, uint16 o) const { return ((uint32_t)s << 4) + o; }
	uint32_t ptLin(uint32_t pt) const { return (((pt >> 16) & 0xFFFFu) << 4) + (uint16_t)pt; }  // RealPt -> linear
	uint8_t rd8(uint32_t a) const { return _cpu->readMem8(a & 0xFFFFFu); }
	uint16_t rd16(uint32_t a) const { return _cpu->readMem16(a & 0xFFFFFu); }
	void wr8(uint32_t a, uint8_t v) { _cpu->writeMem8(a & 0xFFFFFu, v); }
	void wr16(uint32_t a, uint16_t v) { _cpu->writeMem16(a & 0xFFFFFu, v); }
	uint32_t rd32(uint32_t a) const { return _cpu->readMem32(a & 0xFFFFFu); }
	void wr32(uint32_t a, uint32_t v) { _cpu->writeMem32(a & 0xFFFFFu, v); }
	std::string guestStr(uint32_t addr, int maxlen = 80) const;
	std::string hostPathOf(const std::string &guestName) const;
	void setCF(bool c);
	void setErr(uint16_t e) { _errlevel = (uint8_t)e; }
	void iret(Stjr86Cpu &cpu);
	void dosExit(Stjr86Cpu &cpu);   // STI + write handler flags into frame + IRET

	// ---- MCB chain (dos_memory.cpp) ----
	uint16_t mcbSize(uint16 segm) const { return rd16(segm * 16u + 3); }
	char mcbType(uint16 segm) const { return (char)rd8(segm * 16u); }
	void setMcbType(uint16 segm, char t) { wr8(segm * 16u, (uint8_t)t); }
	void setMcbSize(uint16 segm, uint16 v) { wr16(segm * 16u + 3, v); }
	void setMcbPsp(uint16 segm, uint16 v) { wr16(segm * 16u + 1, v); }
	uint16_t mcbPsp(uint16 segm) const { return rd16(segm * 16u + 1); }
	void compressMemory();
	bool allocMemory(uint16 *seg, uint16 *size);
	bool resizeMemory(uint16 segment, uint16 *blocks);
	bool freeMemory(uint16 segment);

	// ---- files ----
	int handleOf(uint16_t h);
	bool openFile(const std::string &name, uint16_t flags, uint16_t *handle);
	bool createFile(const std::string &name, uint16_t attr, uint16_t *handle);   // DOS_CreateFile
	bool closeFile(uint16_t h);
	bool readFile(uint16_t h, uint32_t buf, uint16_t *count);
	bool writeFile(uint16_t h, uint32_t buf, uint16_t *count);
	bool seekFile(uint16_t h, int32_t *pos, uint8_t kind, uint32_t *newpos);
	bool getFileAttr(const std::string &name, uint16_t *attr);
	uint16_t devInfo(uint16_t h);

	// ---- INT 21h sub-functions ----
	bool int21(Stjr86Cpu &cpu);
	bool ioctl(Stjr86Cpu &cpu);
	// INT 21h AH=4E (next=false) / AH=4F (next=true): DOSBox DOS_FindFirst +
	// localDrive::FindNext. Returns false with _errlevel set (18 = no more files).
	bool findFirst(Stjr86Cpu &cpu, bool next);
	std::string canonName(const std::string &name);   // DOSBox DOS_MakeName

	// ---- other vectors ----
	bool int20(Stjr86Cpu &cpu);
	bool int10(Stjr86Cpu &cpu);
	void vgaSetMode13(bool clearmem);
	void vgaSetModeGeneric(uint16_t mode, bool clearmem);
	bool int33(Stjr86Cpu &cpu);
	bool int1a(Stjr86Cpu &cpu);
	bool int15(Stjr86Cpu &cpu);
	bool int11(Stjr86Cpu &cpu);
	bool int12(Stjr86Cpu &cpu);
	bool int13(Stjr86Cpu &cpu);
	bool int17(Stjr86Cpu &cpu);
	bool int2f(Stjr86Cpu &cpu);

	struct FindEnt { std::string shortname, orgname; bool isDir; };
	std::vector<FindEnt> _findList;   // directory listing of the running search
	std::string _findHostDir;
	size_t _findPos = 0;

	// ---- ISO 9660 drive (D:) ----
	StjrIso _iso;
	std::string _isoPath;           // explicit ISO/D: image path (set via setIsoPath)
public:
	void setIsoPath(const std::string &p) { _isoPath = p; }
private:
	bool openIso();
	bool findFirstIso(Stjr86Cpu &cpu, const std::string &dir, uint32_t dta);
	bool findNextIso(Stjr86Cpu &cpu, uint32_t dta);
	bool isoOpenFile(const std::string &name, uint16_t flags, uint16_t *handle);
	int  _isoIter = -1;              // the last isoDrive directory iterator we allocated (debug)
	uint8_t driveOf(const std::string &name) const;    // 'C'->2, 'D'->3, else the default drive

	/* ---- Sound Blaster 16 / MPU-401 register model (SB base 0x220) ----
	   Mirrors DOSBox src/hardware/sblaster.cpp read_sb()/write_sb(), CTMIXER_Read/Write
	   and DSP_DoReset/DSP_DoWrite for sbtype=sb16, sbbase=220, irq=7, dma8=1, dma16=5
	   (the oracle's defaults).  Modelled: the whole register/status interface, which is
	   what the game touches thousands of times and what makes a driver hang or not.
	   NOT modelled: the DSP sample path (DMA transfer, mixer callback, IRQ raising) -
	   those are driven by DOSBox's emulated timer and belong to the live audio backend. */
	/* 8237 DMA controller: 4 channels on PIC 1 (8-bit, 0-3), 4 on PIC 2 (16-bit, 4-7).
	 * STJR uses DMA 1 (8-bit, SB DSP) and DMA 5 (16-bit, SB16 DSP).  We model only the
	 * fields the DSP path reads/writes: addr, count, page, DMA16, masked, autoinit.
	 * flipflop tracks the 8237 byte flip-flop per controller. */
	struct StjrDmaChan {
		uint16_t baseAddr = 0, currAddr = 0;
		uint16_t baseCnt = 0,  currCnt = 0;
		uint8_t  page = 0;
		bool     dma16 = false, masked = true, autoinit = false;
	};
	struct StjrDma {
		StjrDmaChan ch[8];
		StjrDma() { for (int c = 4; c < 8; c++) ch[c].dma16 = true; }   // ctrl 1 = 16-bit (IBM PC/AT)
		uint8_t     flipFlop[2] = {0, 0};   // byte flip-flop per 8237 controller
		uint8_t     command = 0, status = 0, request = 0, writeReq = 0, mode = 0;
		// Single-channel write reg (port 0x0B for ctrl 0, 0xD6 for ctrl 1)
	};
	StjrDma _dma;
	uint32_t dmaPageBase(int c) const {
		// DOSBox: pagebase = pagenum << (16 + DMA16); for DMA16 channel the offset is
		// in 16-bit words, so the linear byte address is (page << 17) | (currAddr << 1).
		return ((uint32_t)_dma.ch[c].page) << (16 + (_dma.ch[c].dma16 ? 1 : 0));
	}
	uint32_t dmaLinear(int c) const {
		if (_dma.ch[c].dma16) return dmaPageBase(c) + ((uint32_t)_dma.ch[c].currAddr << 1);
		return dmaPageBase(c) + _dma.ch[c].currAddr;
	}
	uint8_t  dmaPage(int c) const { return _dma.ch[c].page; }
	uint16_t dmaAddr(int c) const { return _dma.ch[c].currAddr; }
	void dmaMask(int c, bool m) { _dma.ch[c].masked = m; }
	void dmaClearMask(int c) { _dma.ch[c].masked = false; }
	void dmaAdvance(int c, uint32_t bytes) {
		if (_dma.ch[c].dma16) _dma.ch[c].currAddr = (uint16_t)(_dma.ch[c].currAddr + (bytes >> 1));
		else                  _dma.ch[c].currAddr = (uint16_t)(_dma.ch[c].currAddr + bytes);
		if (_dma.ch[c].currCnt >= bytes) _dma.ch[c].currCnt -= (uint16_t)bytes;
		else _dma.ch[c].currCnt = 0;
	}

	/* DSP audio engine: when DMA is active, consume `bytes` per `hostMs` and push
	 * samples into an output ring.  We don't decode ADPCM (STJR doesn't use it). */
	struct StjrAudioBuf {
		int16_t buf[16384];
		int     head = 0, tail = 0;     // ring indices
		int     used() const { return (head - tail + 16384) & 16383; }
		void    push(int16_t v) { if (used() < 16380) { buf[head] = v; head = (head + 1) & 16383; } }
		int     pop(int16_t *dst, int n) {
			int got = 0;
			while (got < n && tail != head) { dst[got++] = buf[tail]; tail = (tail + 1) & 16383; }
			return got;
		}
	};
	StjrAudioBuf _audio8, _audio16;
	StjrAudioBuf _spkBuf;     // PC speaker ring, samples at kSpkMixerRate
	int      _spkPhaseLastFreq = -1;
	uint32_t _spkPhaseRemainder = 0;

	/* DSP DMA transfer state (mirrors DOSBox sb.dma / sb.mode / sb.freq / sb.speaker).
	 * sbMode: 0=MODE_NONE, 1=MODE_DMA, 2=MODE_DMA_MASKED, 3=MODE_DMA_PAUSE, 4=MODE_DAC, 5=MODE_ADC. */
	struct {
		int      mode = 0;
		int      dmaMode = 0;     // 0=NONE 2=DMA_8 3=DMA_16 (we skip ADPCM modes 1-3)
		uint32_t total = 0;       // bytes per block
		uint32_t left = 0;        // bytes left in this block
		bool     autoinit = false, stereo = false, sign = false;
		int      dmaChan = 1;     // 1 or 5 (SB16 defaults)
		int      freq = 22050;    // sample rate (Hz)
		int      rate = 22050;    // dma rate (samples/sec, scaled for stereo/16-bit)
		int      min = 0;         // min bytes per tick (rate*3/1000)
		bool     speaker = false;
		bool     irq8 = false, irq16 = false;   // DOSBox sb.irq.pending_8bit / pending_16bit
		uint64_t lastTickMs = 0;  // last time we drained DMA (host ms)
		uint32_t fracAcc = 0;     // fractional sample accumulator (<<16) for sub-ms rates
	} _dspDma;

	/* PC speaker: PIT counter 2 drives a square wave into the speaker when port 0x61
	 * bit 1 (speaker enable) is set.  We compute the current phase from hostMs and
	 * gate * counter frequency.  The PIT model gives us counter 2 reload value and
	 * gate via _pit. */
	struct {
		bool     enabled = false;     // port 0x61 bit 1
		bool     gate = false;        // PIT gate (port 0x61 bit 0)
		int      freq = 0;            // computed from PIT counter 2 reload
		uint64_t lastTickMs = 0;      // last drain hostMs
		bool     lastTickInit = false;
		uint64_t phaseAcc = 0;        // 32.32 fixed-point phase (cycles elapsed at mixerRate)
		bool     phaseInit = false;   // reset phase when freq changes
	} _spk;

	struct StjrSb {
		/* CT mixer (0x224 index / 0x225 data) */
		uint8_t mixerIndex = 0;
		uint8_t master[2] = {31, 31}, dac[2] = {31, 31}, fm[2] = {31, 31};
		uint8_t cda[2] = {0, 0}, lin[2] = {0, 0}, mic = 0;
		bool stereo = false, filtered = false;
		uint8_t unhandled[256];
		/* DSP */
		uint8_t dspState = 0;              // 0 = DSP_S_NORMAL, 1 = DSP_S_RESET, 2 = DSP_S_RESET_WAIT
		uint8_t writeBusy = 0;
		uint8_t dspCmd = 0, cmdLen = 0, inPos = 0, inData[8];
		uint8_t lastval = 0xaa;            // sb.dsp.out.lastval (DOSBox initialises it to 0xaa)
		uint8_t outUsed = 0, outPos = 0;   // sb.dsp.out ring (DOSBox DSP_BUFSIZE 64); nothing feeds it yet
		uint8_t outQueue[64];
		bool pending8 = false, pending16 = false;
		/* DOSBox schedules DSP_FinishReset as a PIC event 20us after the reset release;
		   that event is what queues the 0xaa self-test byte the driver then reads.  With
		   cycles=100000 (100k instructions per ms) the event can land anywhere in the next
		   ~100k instructions, so the number of 0x22e polls a driver makes before it sees it
		   is pure timing.  Measured in the oracle capture: 87 polls of 0x22e in both SB init
		   bursts.  Modelled as a poll countdown; STJR_SB_RESET_DELAY
		   overrides it.  0 = finish immediately (safe for live play: the driver sees the
	   self-test answer on its first poll). */
		int resetDelay = 87;
		int resetWait  = 0;
		uint8_t irq = 7, dma8 = 1, dma16 = 5;
		uint64_t cmds = 0;                 // DSP commands seen (diagnostics)
		StjrSb() { std::memset(unhandled, 0, sizeof(unhandled)); std::memset(inData, 0, sizeof(inData)); std::memset(outQueue, 0, sizeof(outQueue)); }
	};
	StjrSb _sb;
	StjrVga _vga;                        // VGA/S3 registers (stjr86vga.h)
	/* 8259 PIC interrupt mask registers.  DOSBox keeps irqs[].masked (all false at reset,
	   then set by write_data); after DOS boot + the game's own driver setup the values
	   are 0xf8 (IRQ0/1/2 live) and 0xec, which is what the capture reads at seq 38. */
	uint8_t _picImr[2] = {0xf8, 0xec};
	void    sbFinishReset();
	void    sbTick();          // advance the deferred DSP_FinishReset PIC event
	uint8_t sbCtmixerRead();
	void    sbCtmixerWrite(uint8_t val);
public:
	StjrSb &sb() { return _sb; }
	uint32_t dmaLinearPub(int c) const {
		if (_dma.ch[c].dma16) return ((uint32_t)_dma.ch[c].page << 17) + ((uint32_t)_dma.ch[c].currAddr << 1);
		return ((uint32_t)_dma.ch[c].page << 16) + _dma.ch[c].currAddr;
	}
	uint8_t  dmaPagePub(int c) const { return _dma.ch[c].page; }
	uint16_t dmaAddrPub(int c) const { return _dma.ch[c].currAddr; }
	void    sbDspDoReset(uint8_t val);
	void    sbDspDoWrite(uint8_t val);
	void    sbDspDoCommand(uint8_t cmd, const uint8_t *args, int nargs);
	void    sbDmaStart(int dmaMode, uint32_t length, bool autoinit, bool stereo, bool sign);
	void    sbAudioDrain(uint64_t hostMs);
	int     sbAudioPop(int16_t *dst, int n) { int g = _audio16.pop(dst, n); return g + _audio8.pop(dst + g, n - g); }
	bool    sbAudioPending() const { return _audio8.used() > 0 || _audio16.used() > 0; }
	// M16: master volume from CT mixer (0..31, mapped to 0..255 by the caller).
	int     sbMasterVolume() const { return (_sb.master[0] + _sb.master[1]) / 2; }
	// PC speaker waveform: fills _spkBuf with square-wave samples at 22050 Hz.
	static const int kSpkMixerRate = 22050;
	void    spkAudioDrain(uint64_t hostMs);
	int     spkAudioPop(int16_t *dst, int n) { return _spkBuf.pop(dst, n); }
	bool    spkAudioPending() const { return _spkBuf.used() > 0; }
	int     sbAudioRate() const { return _dspDma.freq; }
	int     sbDmaLeft() const { return (int)_dspDma.left; }
	int     sbMode() const { return _dspDma.mode; }
	// Pure accessors (no behaviour change) for driver diagnostics: the exact DMA
	// linear address the SB engine reads samples from, plus the channel/page/addr.
	int     sbDmaChan() const { return _dspDma.dmaChan; }
	uint32_t sbDmaLin() const { return dmaLinear(_dspDma.dmaChan); }
	uint8_t  sbDmaPage() const { return _dma.ch[_dspDma.dmaChan].page; }
	uint16_t sbDmaAddr() const { return _dma.ch[_dspDma.dmaChan].currAddr; }
	void    setSpeakerEnable(bool on) { _spk.enabled = on; }
	int     spkFreq() const { return _spk.freq; }
	bool    spkActive() const { return _spk.enabled && _spk.gate && _spk.freq > 0; }

	// ---- keyboard / INT 16h (stjr86kbd) ----
	StjrKbd _kbd;                   // 8042 + BIOS BDA ring + INT 16h (DOSBox keyboard.cpp/bios_keyboard.cpp)
	StjrPit _pit;                   // 8253/8254 PIT: ctr0 timer IRQ0, ctr2 speaker gate (hardware/timer.cpp)
	uint16_t _firstMCB = 0x0117;
	uint16_t _memStrat = 0;
	std::string _cwd = "/TREK2";
	std::set<uint16_t> _openHandles;
	int _dateYear = 2026, _dateMonth = 1, _dateDay = 1;
	int _timeH = 0, _timeM = 0, _timeS = 0, _timeHundredths = 0;
	uint8_t _verify = 0, _indos = 0;
	// ---- mouse state (INT 33h, mirroring DOSBox src/ints/mouse.cpp `mouse`) ----
	void    mouseNewVideoMode();
	void    mouseReset();
	void    mouseSetSensitivity(uint16_t px, uint16_t py, uint16_t dspeed);
	int16_t _mMinX = 0, _mMaxX = 639, _mMinY = 0, _mMaxY = 199;
	int16_t _mGranMask = (int16_t)0xffff;
	float   _mX = 0, _mY = 0, _mMickeyX = 0, _mMickeyY = 0;
	float   _mMickeyPPX = 0, _mMickeyPPY = 0;   // mickeysPerPixel_x/y (INT 33h AH=0B)
	// pixelPerMickey_x/y and senv_x/y drive the hostMouseMotion() math; these mirror
	// DOSBox mouse.cpp:pixelPerMickey_x and :senv_x exactly.  Defaults from Mouse_Reset
	// (Mouse_SetMickeyPixelRate(8,16) + Mouse_SetSensitivity(50,50,50)) are 1.0, 0.5,
	// 1.0, 1.0.  These fields are NEW to M4 (live mouse input) and do not affect
	// any pre-M4 code path.
	float   _mPixPerMickeyX = 1.0f, _mPixPerMickeyY = 0.5f;
	float   _mSenvX = 1.0f, _mSenvY = 1.0f;
	uint16_t _mButtons = 0, _mHidden = 1, _mOldHidden = 1;
	uint16_t _mLastPX[3] = {0,0,0}, _mLastPY[3] = {0,0,0};
	uint16_t _mTimesP[3] = {0,0,0}, _mTimesR[3] = {0,0,0};
	uint16_t _mSubSeg = 0, _mSubOfs = 0, _mSubMask = 0;
	uint16_t _mLanguage = 0, _mDoubleSpeed = 64, _mCursorType = 0;
	int16_t  _mHotX = 0, _mHotY = 0;
	uint16_t _mTextAnd = 0, _mTextXor = 0;
	uint16_t _mUpdX0 = 1, _mUpdY0 = 1, _mUpdX1 = 1, _mUpdY1 = 1;
	uint16_t _mSenvXVal = 0, _mSenvYVal = 0, _mDSpeedVal = 0;
	uint8_t  _mPage = 0, _mMode = 0;
	bool     _mEnabled = true;
	uint64_t _irqCallbacks = 0;
	uint8_t  _curDrive = 2;               // DOS_GetDefaultDrive(): DOSBox boots with C:
	void    pspSetFileHandle(uint8_t h, uint8_t v) { wr8(((uint32_t)_psp << 4) + 0x18 + h, v); }
	void    romTimerTick();
};

} // namespace Startrek
#endif

// stjr86kern.cpp — DOSBox-semantics DOS kernel (see stjr86kern.h).
// Every function mirrors DOSBox 0.74-3 (src/dos/dos.cpp, dos_memory.cpp,
// dos_files.cpp, dos_ioctl.cpp).  DOSBox is the oracle for this project.
#include "stjr86kern.h"
#include "stjr86kbd.h"
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cstdarg>
#include <cctype>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <strings.h>
#include <algorithm>

namespace Startrek {

// DOSBox include/dos_inc.h:74: enum { MCB_FREE=0x0000, MCB_DOS=0x0008 }  (owner 0 == free block)
static const uint16 MCB_FREE = 0x0000, MCB_DOS = 0x0008;
static const uint16 DOS_MEM_START = 0x0020;
// DOSBox error codes
static const uint16 ERR_FUNCTION_INVALID = 1, ERR_FILE_NOT_FOUND = 2, ERR_PATH_NOT_FOUND = 3,
                    ERR_TOO_MANY_OPEN = 4, ERR_INVALID_HANDLE = 6, ERR_MCB_DESTROYED = 7,
                    ERR_INSUFFICIENT_MEMORY = 8, ERR_FORMAT_INVALID = 11, ERR_INVALID_DATA = 23,
                    ERR_NO_MORE_FILES = 18;

void Stjr86Kernel::init(Stjr86Cpu *cpu, const char *rootDir) {
	_cpu = cpu;
	_root = rootDir;
	_vga.reset();          // the VGA/S3 register file as the oracle has it at .COM entry
	_kbd.attach(cpu); _kbd.reset();   // 8042 + BDA ring (BIOS_SetupKeyboard/InitBiosSegment)
	_pit.reset();                     // 8253/8254: ctr0 mode-3 timer, ctr2 speaker gate (TIMER ctor)
	if (_root.size() && _root.back() == '/') _root.pop_back();
	// Default DOS CWD is "\TREK2" (the GOG install layout the golden replays use).
	// A build whose data lives at the C:\ root (e.g. an extracted-run dir) needs
	// "\"; the harness overrides it via STJR_CWD without touching the default.
	if (const char *cw = getenv("STJR_CWD")) _cwd = cw;
	// D: is the game CD: the oracle runs `imgmount D .../STJR1.dat -t iso -fs iso`
	if (!openIso() && getenv("STJR_DEBUG"))
		fprintf(stderr, "[iso] D: not mounted (%s)\n", getenv("STJR_ISO_D") ? getenv("STJR_ISO_D") : "STJR1.dat");
	// DOSBox run_internal(): dos.dta(RealMake(newpsp.GetSegment(), 0x80))
	_dta = ((uint32_t)_psp << 16) | 0x80;   // packed seg:off, exactly as dos.dta
	// SFT entries 0..2 are the console devices (info 0x80D3); DOSBox leaves 3+ free,
	// so the first file an application opens lands on SFT entry 3.  The job file table
	// in the PSP (PSP+0x18, DOS_PSP::files[]) mirrors that: the reference snapshot has
	// 01 01 01 00 02 there, i.e. handles 0-2 -> SFT 1, handle 3 -> SFT 0, handle 4 -> SFT 2.
	for (int i = 0; i < 3; i++) {
		_sft[i].used = true; _sft[i].f = nullptr; _sft[i].info = 0x80D3;
		_sft[i].drive = 0xFF; _sft[i].name = "CON";
	}
	_handle[0] = _handle[1] = _handle[2] = 1;
	_handle[3] = 0;
	_handle[4] = 2;
	for (int i = 5; i < 32; i++) { _handle[i] = -1; _sft[i] = StjrSft{}; }
	// MCB chain in the reference snapshot starts at 0x0117 (umb=true: DOS lives at 0x0118)
	_firstMCB = 0x0117;
	_dataSeg = 0x0118;
}

uint16_t Stjr86Kernel::seg(uint16 id) const {
	switch (id) {
	case 0: return _cpu->r.es;
	case 1: return _cpu->r.ss;
	case 3: return _cpu->r.cs;
	default: return _cpu->r.ds;
	}
}

void Stjr86Kernel::setCF(bool c) { _cpu->setFlag(Stjr86Cpu::fCF, c); }

// Every DOSBox DOS service ends in a callback IRET: emulate it.
// How a DOSBox DOS/BIOS service hands control back.  The ROM trampoline is
// STI / callback / IRET, and the C++ service writes the flags it computed (its
// CF = success/error, ...) into the interrupt frame before that IRET, so the
// caller sees the *handler's* flags, not the ones it pushed.  Verified against
// the oracle: INT 21h AH=3E with an invalid handle turns CF 0 -> 1, and the
// frame word at SS:SP+4 in guest RAM holds the new value.
void Stjr86Kernel::dosExit(Stjr86Cpu &cpu) {
	cpu.flags |= (1u << 9);   // fIF                 // STI of the CB_INT21 trampoline
	wr16(cpu.segOff(cpu.r.ss, cpu.r.sp) + 4, cpu.flags & 0xFFFF);
	iret(cpu);
}

void Stjr86Kernel::iret(Stjr86Cpu &cpu) {
	uint16_t nip = rd16(cpu.segOff(cpu.r.ss, cpu.r.sp)); cpu.r.sp += 2;
	uint16_t ncs = rd16(cpu.segOff(cpu.r.ss, cpu.r.sp)); cpu.r.sp += 2;
	uint16_t nfl = rd16(cpu.segOff(cpu.r.ss, cpu.r.sp)); cpu.r.sp += 2;
	cpu.ip = nip; cpu.r.cs = ncs; cpu.flags = nfl;
}

std::string Stjr86Kernel::guestStr(uint32_t addr, int maxlen) const {
	std::string s;
	for (int i = 0; i < maxlen; i++) {
		uint8_t c = rd8(addr + i);
		if (!c) break;
		s.push_back((char)c);
	}
	return s;
}

// DOS filenames are case-insensitive (DOSBox's DirManager compares names with strcasecmp),
// while the host filesystem usually is not -- the GOG data on disk is UPPER CASE.  Resolve
// one path component, preferring an exact match and falling back to a case-insensitive one.
static std::string ciEntry(const std::string &dir, const std::string &name) {
	std::string exact = dir + "/" + name;
	struct stat st;
	if (stat(exact.c_str(), &st) == 0) return name;
	DIR *d = opendir(dir.c_str());
	if (!d) return name;
	std::string found;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strcasecmp(e->d_name, name.c_str()) == 0) { found = e->d_name; break; }
	}
	closedir(d);
	return found.empty() ? name : found;
}

// Guest path -> host path.  C: is the game directory; D: (the CD ISO) is served by a
// later phase (P7), Z: is DOSBox's virtual COM.
std::string Stjr86Kernel::hostPathOf(const std::string &guestName) const {
	std::string n = guestName;
	for (auto &c : n) if (c == '/') c = '\\';
	size_t p = 0;
	if (n.size() >= 2 && n[1] == ':') {
		char drv = (char)tolower(n[0]);
		if (drv != 'c') return "";
		p = 2;
	}
	bool abs = (p < n.size() && n[p] == '\\');
	std::string path = abs ? _root : (_root + _cwd);
	std::string rest = n.substr(p);
	std::vector<std::string> parts, out;
	std::string cur;
	for (char c : rest) {
		if (c == '\\') { if (!cur.empty()) parts.push_back(cur); cur.clear(); }
		else if (c != ':') cur.push_back(c);   // keep the guest's case: DOSBox hands the
		// name straight to the host FS (new files are created with that exact case);
		// ciEntry() still resolves existing entries case-insensitively.
	}

	if (!cur.empty()) parts.push_back(cur);
	for (auto &pc : parts) {
		if (pc == ".") continue;
		if (pc == "..") { if (!out.empty()) out.pop_back(); continue; }
		out.push_back(pc);
	}
	std::string host = path;
	for (auto &pc : out) host += "/" + ciEntry(host, pc);
	return host;
}

// ---------------------------------------------------------------- file search
// INT 21h AH=4E/AH=4F. Ported semantics of DOSBox DOS_FindFirst()/DOS_FindNext()
// (src/dos/dos_files.cpp) + localDrive::FindFirst/FindNext (drive_local.cpp) +
// DOS_DTA (dos_classes.cpp) + DOS_Drive_Cache (drive_cache.cpp).
//
// DTA search record (at the linear address ptLin(_dta); _dta itself is packed seg:off):
//   +0 sdrive  +1..8 sname[8]  +9..11 sext[3]  +12 sattr
//   +13 dirID  +15 dirCluster  +17 fill[4]      (not written by SetupSearch)
//   +21 attr   +22 time  +24 date  +26 size(32)  +30 name ASCIIZ (13 bytes)

static void upcaseStr(std::string &s) { for (char &c : s) if (c >= 'a' && c <= 'z') c = (char)(c - 32); }

// DOSBox WildFileCmp() (src/dos/drives.cpp): 8.3 matching with * and ?
static bool wildFileCmp(const char *file, const char *wild) {
	char file_name[9], file_ext[4], wild_name[9], wild_ext[4];
	strcpy(file_name, "        "); strcpy(file_ext, "   ");
	strcpy(wild_name, "        "); strcpy(wild_ext, "   ");
	const char *fe = strrchr(file, '.');
	if (fe) {
		size_t n = (size_t)(fe - file); if (n > 8) n = 8;
		memcpy(file_name, file, n);
		fe++;
		size_t l = strlen(fe); memcpy(file_ext, fe, l > 3 ? 3 : l);
	} else { size_t l = strlen(file); memcpy(file_name, file, l > 8 ? 8 : l); }
	const char *we = strrchr(wild, '.');
	if (we) {
		size_t n = (size_t)(we - wild); if (n > 8) n = 8;
		memcpy(wild_name, wild, n);
		we++;
		size_t l = strlen(we); memcpy(wild_ext, we, l > 3 ? 3 : l);
	} else { size_t l = strlen(wild); memcpy(wild_name, wild, l > 8 ? 8 : l); }
	for (int i = 0; i < 8; i++) {
		if (file_name[i] >= 'a' && file_name[i] <= 'z') file_name[i] = (char)(file_name[i] - 32);
		if (wild_name[i] >= 'a' && wild_name[i] <= 'z') wild_name[i] = (char)(wild_name[i] - 32);
	}
	for (int i = 0; i < 3; i++) {
		if (file_ext[i] >= 'a' && file_ext[i] <= 'z') file_ext[i] = (char)(file_ext[i] - 32);
		if (wild_ext[i] >= 'a' && wild_ext[i] <= 'z') wild_ext[i] = (char)(wild_ext[i] - 32);
	}
	size_t r = 0;
	while (r < 8) {
		if (wild_name[r] == '*') goto checkext;
		if (wild_name[r] != '?' && wild_name[r] != file_name[r]) return false;
		r++;
	}
checkext:
	r = 0;
	while (r < 3) {
		if (wild_ext[r] == '*') return true;
		if (wild_ext[r] != '?' && wild_ext[r] != file_ext[r]) return false;
		r++;
	}
	return true;
}

// DOSBox DOS_Drive_Cache::CreateShortName(): the 8.3 name the guest sees.
static void makeShortName(const std::string &org, std::string &out, std::set<std::string> &taken) {
	std::string t = org;
	upcaseStr(t);
	std::string ns;
	for (char c : t) if (c != ' ') ns.push_back(c);
	bool createShort = (ns.size() != t.size());   // RemoveSpaces() reports a change
	t = ns;
	size_t dot = t.find('.');
	if (dot != std::string::npos && strlen(t.c_str() + dot) > 4) {
		while (!t.empty() && t[0] == '.') t.erase(t.begin());
		createShort = true;
		dot = t.find('.');
	}
	size_t len = (dot == std::string::npos) ? t.size() : dot;
	if (len > 8) createShort = true;
	if (!createShort && taken.count(t)) createShort = true;   // duplicate short name
	if (!createShort) { out = t; taken.insert(out); return; }
	std::string ext;
	if (dot != std::string::npos) { size_t rd = t.rfind('.'); ext = t.substr(rd); if (ext.size() > 4) ext.resize(4); }
	for (int n = 1; ; n++) {
		char nbuf[8]; snprintf(nbuf, sizeof nbuf, "%d", n);
		size_t bl = strlen(nbuf);
		size_t tocopy = (len + bl + 1 > 8) ? ((bl + 1 < 8) ? (8 - bl - 1) : 0) : len;
		std::string sn = t.substr(0, tocopy) + "~" + nbuf + ext;
		if (sn.size() > 12) sn.resize(12);
		if (!taken.count(sn)) { out = sn; taken.insert(out); return; }
	}
}

// DOSBox DOS_MakeName(): canonical, upper-case, back-separated path (drive dropped;
// only C: is mounted here) resolved against the current directory.
std::string Stjr86Kernel::canonName(const std::string &name) {
	if (name.empty() || name[0] == ' ') { setErr(ERR_FILE_NOT_FOUND); return ""; }
	size_t p = 0;
	if (name.size() >= 2 && name[1] == ':') p = 2;
	std::string up;
	for (size_t i = p; i < name.size(); i++) {
		char c = name[i];
		if (c >= 'a' && c <= 'z') { up.push_back((char)(c - 32)); continue; }
		if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) { up.push_back(c); continue; }
		if (c == '/') { up.push_back('\\'); continue; }
		if (c == ' ') continue;                       // a separator for DOSBox
		if (strchr("\\$#@()!%{}~_-.<>*?&'+^", c) || (unsigned char)c == 246 || (unsigned char)c == 255 ||
		    (unsigned char)c == 0xa0 || (unsigned char)c == 0xe5 || (unsigned char)c == 0xbd) { up.push_back(c); continue; }
		setErr(ERR_PATH_NOT_FOUND); return "";
	}
	std::vector<std::string> parts;
	// DOSBox keeps a *per-drive* current directory (drive_local.cpp _curdirs[]); C: is the
	// game directory (TREK2), D: (the ISO) is always its root.  A drive-relative name
	// ("D:*.*") therefore resolves against that drive's own cwd, not C's.
	std::string base = _cwd;
	if (name.size() >= 2 && name[1] == ':') {
		char d = (char)tolower(name[0]);
		if (d != 'c') base.clear();
	}
	if (!up.empty() && up[0] == '\\') base.clear();
	std::string comp;
	std::vector<std::string> seed;
	size_t start = 0;
	while (start <= base.size()) {
		size_t e = base.find('/', start);
		if (e == std::string::npos) e = base.size();
		if (e > start) seed.push_back(base.substr(start, e - start));
		start = e + 1;
		if (start == std::string::npos) break;
	}
	for (auto &s : seed) parts.push_back(s);
	auto handle = [&](const std::string &x) {
		if (x.empty()) return;
		if (x == ".") return;
		size_t i = 0;
		while (i < x.size() && x[i] == '.') i++;
		if (i == x.size() && x.size() > 1) {          // only dots: go up (len-1) levels
			for (size_t k = 1; k < x.size(); k++) if (!parts.empty()) parts.pop_back();
			return;
		}
		parts.push_back(x);
	};
	for (char c : up) {
		if (c == '\\') { handle(comp); comp.clear(); }
		else comp.push_back(c);
	}
	handle(comp);
	std::string full;
	for (auto &pc : parts) full += "\\" + pc;
	return full;
}

// ---------------------------------------------------------------------------
// ISO 9660 CD-ROM drive (D:) — a port of DOSBox src/dos/drive_iso.cpp (isoDrive)
// plus src/dos/drives.cpp Set_Label() and src/dos/dos_mscdex.cpp GetVolumeName().
// The oracle mounts it with `imgmount D /workspace/tmp/gogcap/STJR1.dat -t iso -fs iso`.
//
// Everything the guest can observe is reproduced: PVD validation, the isoDirEntry
// name munging (';' version, trailing dot, >8-char names, 12-char cap), the quirky
// sector/entry advance of GetNextDirEntry, the FindFirst/FindNext filter chain, the
// volume-label cases, and isoFile's read-only sector-based read/seek.  Iterator ids
// and the sector hash are host-side bookkeeping, exactly like DOSBox's.
// ---------------------------------------------------------------------------

static void isoRtrim(char *s) { size_t n = strlen(s); while (n && (unsigned char)s[n - 1] <= ' ') s[--n] = 0; }

// DOSBox Set_Label() (src/dos/drives.cpp)
static void isoSetLabel(const char *input, char *output, bool cdrom) {
	int togo = 8, vnamePos = 0, labelPos = 0;
	bool point = false;
	while (togo > 0) {
		if (input[vnamePos] == 0) break;
		if (!point && input[vnamePos] == '.') { togo = 4; point = true; }
		output[labelPos] = cdrom ? input[vnamePos] : (char)toupper((unsigned char)input[vnamePos]);
		labelPos++; vnamePos++; togo--;
		if (togo == 0 && !point) {
			if (input[vnamePos] == '.') vnamePos++;
			output[labelPos] = '.'; labelPos++; point = true; togo = 3;
		}
	}
	output[labelPos] = 0;
	// trailing dot removed, except the cdrom 8-char+dot case (MSCDEX bug, fifa96)
	if (labelPos > 0 && output[labelPos - 1] == '.' && !(cdrom && labelPos == 9)) output[labelPos - 1] = 0;
}

static uint16_t isoPackDate(int y, int m, int d) {
	return (uint16_t)((((y - 1980) & 0x7f) << 9) | ((m & 0x3f) << 5) | (d & 0x1f));   // DOS_PackDate
}
static uint16_t isoPackTime(int h, int mi, int s) {
	return (uint16_t)(((h & 0x1f) << 11) | ((mi & 0x3f) << 5) | ((s / 2) & 0x1f));     // DOS_PackTime
}

void StjrIso::close() { if (_f) { fclose(_f); _f = nullptr; } _dataCD = false; }

bool StjrIso::readSector(uint8_t *buf, uint32_t sector) {
	if (!_f) return false;
	if (fseek(_f, (long)sector * STJR_ISO_FRAMESIZE, SEEK_SET) != 0) return false;
	return fread(buf, 1, STJR_ISO_FRAMESIZE, _f) == STJR_ISO_FRAMESIZE;
}

bool StjrIso::readCachedSector(uint8_t **buf, uint32_t sector) {
	int pos = (int)(sector % STJR_ISO_MAX_HASH_TABLE_SIZE);
	HashEntry &he = _sectorHash[pos];
	if (!he.valid || he.sector != sector) {
		if (!readSector(he.data, sector)) return false;
		he.valid = true;
		he.sector = sector;
	}
	*buf = he.data;
	return true;
}

int StjrIso::readDirEntry(StjrIsoEntry *de, uint8_t *data) {
	memcpy(de, data, data[0]);
	if (de->extAttrLength != 0) return -1;                                   // xa not supported
	if (de->fileUnitSize != 0 || de->interleaveGapSize != 0) return -1;      // interleaved not supported
	if (de->length < 33 + de->fileIdentLength) return -1;
	if (de->fileFlags & STJR_ISO_DIRECTORY) {
		if (de->fileIdentLength == 1 && de->ident[0] == 0) strcpy((char *)de->ident, ".");
		else if (de->fileIdentLength == 1 && de->ident[0] == 1) strcpy((char *)de->ident, "..");
		else {
			if (de->fileIdentLength > 200) return -1;
			de->ident[de->fileIdentLength] = 0;
		}
	} else {
		if (de->fileIdentLength > 200) return -1;
		de->ident[de->fileIdentLength] = 0;
		for (uint8_t *p = de->ident; *p; p++) if (*p == ';') *p = 0;         // strreplace(ident, ';', 0)
		size_t tmp = strlen((const char *)de->ident);
		if (tmp > 0 && de->ident[tmp - 1] == '.') de->ident[tmp - 1] = 0;    // no extension -> no trailing dot
	}
	const char *dotpos = strchr((const char *)de->ident, '.');
	if (dotpos && (size_t)(dotpos - (const char *)de->ident) > 8) strcpy((char *)&de->ident[8], dotpos);
	if (strlen((const char *)de->ident) > 12) de->ident[12] = 0;
	return de->length;
}

bool StjrIso::open(const char *path) {
	close();
	memset(_dirIterators, 0, sizeof _dirIterators);
	memset(_sectorHash, 0, sizeof _sectorHash);
	_nextFreeDirIterator = 0;
	_discLabel[0] = 0;
	_f = fopen(path, "rb");
	if (!_f) return false;
	// isoDrive::loadImage()
	uint8_t pvd[STJR_ISO_FRAMESIZE];
	if (!readSector(pvd, STJR_ISO_FIRST_VD) || pvd[0] != 1 ||
	    strncmp((const char *)pvd + 1, "CD001", 5) != 0 || pvd[6] != 1) {
		close();
		return false;
	}
	if (readDirEntry(&_rootEntry, pvd + 156) <= 0) { close(); return false; }
	_dataCD = true;
	// CMscdex::GetVolumeName(): the raw PVD at LBA 16, +40, 31 bytes, rtrim'ed
	char buffer[32];
	memset(buffer, 0, sizeof buffer);
	memcpy(buffer, pvd + 40, 31);
	isoRtrim(buffer);
	isoSetLabel(buffer, _discLabel, true);
	return true;
}

int StjrIso::getDirIterator(const StjrIsoEntry *de) {
	int it = _nextFreeDirIterator;
	DirIterator &di = _dirIterators[it];
	di.currentSector = de->extentLocationL;
	di.endSector = de->extentLocationL + de->dataLengthL / STJR_ISO_FRAMESIZE - 1;
	if (de->dataLengthL % STJR_ISO_FRAMESIZE != 0) di.endSector++;
	di.pos = 0;
	di.valid = true;
	_nextFreeDirIterator = (it + 1) % STJR_ISO_MAX_OPENDIRS;
	return it;
}

bool StjrIso::getNextDirEntry(int handle, StjrIsoEntry *de) {
	bool result = false;
	uint8_t *buffer = nullptr;
	DirIterator &di = _dirIterators[handle];
	if (di.valid && readCachedSector(&buffer, di.currentSector)) {
		if (di.pos >= STJR_ISO_FRAMESIZE || buffer[di.pos] == 0 ||
		    di.pos + buffer[di.pos] > STJR_ISO_FRAMESIZE) {
			if (di.currentSector < di.endSector) {
				di.pos = 0;
				di.currentSector++;
				if (!readCachedSector(&buffer, di.currentSector)) return false;
			} else {
				return false;
			}
		}
		int length = readDirEntry(de, &buffer[di.pos]);
		result = length >= 0;
		di.pos += (uint32_t)length;
	}
	return result;
}

void StjrIso::freeDirIterator(int handle) {
	_dirIterators[handle].valid = false;
	if ((handle + 1) % STJR_ISO_MAX_OPENDIRS == _nextFreeDirIterator) {
		if (_nextFreeDirIterator > 0) _nextFreeDirIterator--;
		else _nextFreeDirIterator = STJR_ISO_MAX_OPENDIRS - 1;
	}
}

bool StjrIso::lookup(StjrIsoEntry *de, const std::string &path) {
	if (!_dataCD) return false;
	*de = _rootEntry;
	if (path.empty()) return true;
	char isoPath[STJR_ISO_MAXPATHNAME];
	size_t n = path.size() >= STJR_ISO_MAXPATHNAME ? STJR_ISO_MAXPATHNAME - 1 : path.size();
	memcpy(isoPath, path.data(), n);
	isoPath[n] = 0;
	for (char *p = isoPath; *p; p++) if (*p == '\\') *p = '/';
	for (char *name = strtok(isoPath, "/"); name != nullptr; name = strtok(nullptr, "/")) {
		bool found = false;
		if (de->fileFlags & STJR_ISO_DIRECTORY) {
			size_t nameLength = strlen(name);
			if (nameLength > 0 && name[nameLength - 1] == '.') name[nameLength - 1] = 0;
			int it = getDirIterator(de);
			while (!found && getNextDirEntry(it, de)) {
				if (strncasecmp((const char *)de->ident, name, STJR_ISO_MAX_FILENAME_LENGTH) == 0) found = true;
			}
			freeDirIterator(it);
		}
		if (!found) return false;
	}
	return true;
}

bool StjrIso::fileStat(const char *name, uint32_t *pos, uint32_t *size, uint16_t *date, uint16_t *time) {
	StjrIsoEntry de;
	if (!lookup(&de, name) || (de.fileFlags & STJR_ISO_DIRECTORY)) return false;   // isoDrive::FileOpen
	*pos = de.extentLocationL * STJR_ISO_FRAMESIZE;
	*size = de.dataLengthL;
	*date = isoPackDate(1900 + de.dateYear, de.dateMonth, de.dateDay);
	*time = isoPackTime(de.timeHour, de.timeMin, de.timeSec);
	return true;
}

bool StjrIso::getAttr(const char *name, uint16_t *attr) {
	StjrIsoEntry de;
	*attr = 0;
	if (!lookup(&de, name)) return false;
	*attr = 0x20 | 0x01;                                        // DOS_ATTR_ARCHIVE | DOS_ATTR_READ_ONLY
	if (de.fileFlags & STJR_ISO_HIDDEN) *attr |= 0x02;
	if (de.fileFlags & STJR_ISO_DIRECTORY) *attr |= 0x10;
	return true;
}

bool StjrIso::allocationInfo(uint16_t *bytesSector, uint8_t *sectCluster, uint16_t *total, uint16_t *freeCl) const {
	*bytesSector = 2048;
	*sectCluster = 1;
	*total = 60000;
	*freeCl = 0;
	return true;
}

bool StjrIso::readBytes(uint32_t absPos, uint8_t *dst, uint32_t &n) {
	// isoFile::Read(): sector cache + the sector-crossing copy loop
	uint32_t want = n;
	uint32_t sector = absPos / STJR_ISO_FRAMESIZE;
	uint32_t sectorPos = absPos % STJR_ISO_FRAMESIZE;
	uint8_t buffer[STJR_ISO_FRAMESIZE];
	if (!readSector(buffer, sector)) { n = 0; return false; }
	uint32_t nowSize = 0;
	while (nowSize < want) {
		uint32_t remSector = STJR_ISO_FRAMESIZE - sectorPos;
		uint32_t remSize = want - nowSize;
		if (remSector < remSize) {
			memcpy(dst + nowSize, buffer + sectorPos, remSector);
			nowSize += remSector;
			sectorPos = 0;
			sector++;
			if (!readSector(buffer, sector)) { n = nowSize; return false; }
		} else {
			memcpy(dst + nowSize, buffer + sectorPos, remSize);
			nowSize += remSize;
		}
	}
	n = nowSize;
	return true;
}

// --------------------------------------------------------- kernel-side D: wiring
bool Stjr86Kernel::openIso() {
	// Candidate D: images, in priority order:
	//   1. explicit path passed by the caller (setIsoPath)
	//   2. STJR_ISO_D environment override (test harness)
	//   3. STJR1.dat (then STJR2.dat) located in the game root directory
	// The ISO 9660 image mounted as D: is the game CD-ROM (fed.vcc, data.vcc, ...).
	std::vector<std::string> cand;
	if (!_isoPath.empty()) cand.push_back(_isoPath);
	if (const char *p = getenv("STJR_ISO_D")) cand.push_back(p);
	if (!_root.empty()) {
		cand.push_back(_root + "/STJR1.dat");
		cand.push_back(_root + "/stjr1.dat");
		cand.push_back(_root + "/STJR2.dat");
	}
	for (auto &c : cand) {
		if (_iso.open(c.c_str())) return true;
	}
	// Named candidates missed: scan the game root for an ISO 9660 image.  StjrIso::open
	// validates the "CD001" primary-volume-descriptor, so trying a wrong file is safe.
	// CD images ship as STJR1.dat/STJR2.dat in the GOG layout but may be .iso/.bin/.cue
	// in others.
	if (!_root.empty()) {
		DIR *d = opendir(_root.c_str());
		if (d) {
			std::vector<std::string> found;
			struct dirent *e;
			while ((e = readdir(d))) {
				std::string nm = e->d_name;
				size_t dot = nm.find_last_of('.');
				if (dot == std::string::npos) continue;
				std::string ext = nm.substr(dot);
				for (auto &ch : ext) ch = (char)tolower(ch);
				if (ext == ".dat" || ext == ".iso" || ext == ".bin")
					found.push_back(_root + "/" + nm);
			}
			closedir(d);
			// Prefer STJR1 / lower-numbered images first (CD1 = the game CD).
			std::sort(found.begin(), found.end());
			for (auto &f : found) {
				if (_iso.open(f.c_str())) return true;
			}
		}
	}
	// Legacy test-harness default (sandbox only).
	return _iso.open("/workspace/tmp/gogcap/STJR1.dat");
}

uint8_t Stjr86Kernel::driveOf(const std::string &name) const {
	if (name.size() >= 2 && name[1] == ':') return (uint8_t)((name[0] | 0x20) - 'a');
	return _curDrive;
}

// DOS_DTA::SetResult() (src/dos/dos_classes.cpp): +21 attr, +22 time, +24 date,
// +26 size, +30 name (13 bytes).  DOSBox copies the name out of a *stack* buffer, so
// the bytes past the NUL still hold the previous result -- reproduced with a static
// buffer here (the local-drive search path relies on the very same quirk).
static void dtaSetResult(Stjr86Cpu &cpu, uint32_t dta, const char *name,
                         uint32_t size, uint16_t date, uint16_t time, uint8_t attr) {
	// dos_classes.cpp:341: MEM_BlockWrite(dta + offsetof(sDTA,name), _name,
	// DOS_NAMELENGTH_ASCII == 13) copies the caller's stack buffer *raw*.  Both
	// callers (drive_iso.cpp:305, drive_local.cpp:274) declare that buffer
	// uninitialised and strcpy into it, so every byte past the new name's NUL is
	// whatever the previous FindFirst/FindNext left at that stack slot.  The two
	// statics below are those two distinct stack slots.
	static char find_name[13];            // isoDrive::FindNext()'s findName[]
	find_name[0] = 0;                     // drive_iso.cpp:306
	if (strlen(name) < 13) strcpy(find_name, name);
	for (int i = 0; i < 13; i++) cpu.writeMem8(dta + 30 + i, (uint8_t)find_name[i]);
	cpu.writeMem8(dta + 21, attr);
	cpu.writeMem8(dta + 22, (uint8_t)(time & 0xFF));  cpu.writeMem8(dta + 23, (uint8_t)(time >> 8));
	cpu.writeMem8(dta + 24, (uint8_t)(date & 0xFF));  cpu.writeMem8(dta + 25, (uint8_t)(date >> 8));
	for (int i = 0; i < 4; i++) cpu.writeMem8(dta + 26 + i, (uint8_t)((size >> (8 * i)) & 0xFF));
}

// the search pattern as DOS_DTA::GetSearchParams() builds it: "NAME.EXT"
static void dtaGetPattern(Stjr86Cpu &cpu, uint32_t dta, char *pat) {
	for (int i = 0; i < 8; i++) pat[i] = (char)cpu.readMem8(dta + 1 + i);
	pat[8] = '.';
	for (int i = 0; i < 3; i++) pat[9 + i] = (char)cpu.readMem8(dta + 9 + i);
	pat[12] = 0;
}

// isoDrive::FindFirst(dir, dta, fcb_findfirst = false)
bool Stjr86Kernel::findFirstIso(Stjr86Cpu &cpu, const std::string &dir, uint32_t dta) {
	StjrIsoEntry de;
	if (!_iso.lookup(&de, dir)) { setErr(ERR_PATH_NOT_FOUND); return false; }
	// get a directory iterator and save its id in the DTA (DOS_DTA::SetDirID)
	_isoIter = _iso.getDirIterator(&de);
	bool isRoot = dir.empty();                     // DOSBox: isRoot = (*dir == 0)
	_iso.setRootFlag(_isoIter, isRoot);
	cpu.writeMem8(dta + 13, (uint8_t)(_isoIter & 0xFF));
	cpu.writeMem8(dta + 14, (uint8_t)(_isoIter >> 8));
	uint8_t sattr = cpu.readMem8(dta + 12);
	char pat[13];
	dtaGetPattern(cpu, dta, pat);
	if (getenv("STJR_DEBUG")) fprintf(stderr, "[isofindfirst] dir=[%s] pat=[%s] attr=%02X label=[%s]\n",
	                                  dir.c_str(), pat, sattr, _iso.label());
	if (sattr == 0x08) {                       // DOS_ATTR_VOLUME: only the disc label
		if (_iso.label()[0]) { dtaSetResult(cpu, dta, _iso.label(), 0, 0, 0, 0x08); return true; }
		setErr(ERR_NO_MORE_FILES);
		return false;
	} else if ((sattr & 0x08) && isRoot && wildFileCmp(_iso.label(), pat)) {
		dtaSetResult(cpu, dta, _iso.label(), 0, 0, 0, 0x08);
		return true;
	}
	return findNextIso(cpu, dta);
}

// isoDrive::FindNext(dta)
bool Stjr86Kernel::findNextIso(Stjr86Cpu &cpu, uint32_t dta) {
	uint8_t sattr = cpu.readMem8(dta + 12);
	char pat[13];
	dtaGetPattern(cpu, dta, pat);
	int it = (int)rd16(dta + 13);                  // DOS_DTA::GetDirID(): the iterator round-trips
	if (!_iso.iteratorValid(it)) { setErr(ERR_NO_MORE_FILES); return false; }
	bool isRoot = _iso.rootFlag(it);
	StjrIsoEntry de;
	while (_iso.getNextDirEntry(it, &de)) {
		uint8_t findAttr = (de.fileFlags & STJR_ISO_DIRECTORY) ? 0x10 : 0x20;
		if (de.fileFlags & STJR_ISO_HIDDEN) findAttr |= 0x02;
		if (isRoot && de.ident[0] == '.') continue;
		if (!wildFileCmp((const char *)de.ident, pat)) continue;
		if (~sattr & findAttr & (0x10 | 0x02 | 0x04)) continue;
		std::string findName((const char *)de.ident);
		upcaseStr(findName);
		dtaSetResult(cpu, dta, findName.c_str(), de.dataLengthL,
		             isoPackDate(1900 + de.dateYear, de.dateMonth, de.dateDay),
		             isoPackTime(de.timeHour, de.timeMin, de.timeSec), findAttr);
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[isofind] [%s] size=%u attr=%02X\n",
		                                  findName.c_str(), de.dataLengthL, findAttr);
		return true;
	}
	_iso.freeDirIterator(it);                      // "after searching the directory, free the iterator"
	if (it == _isoIter) _isoIter = -1;
	setErr(ERR_NO_MORE_FILES);
	return false;
}

// isoDrive::FileOpen() + the SFT/handle bookkeeping of DOS_OpenFile()
bool Stjr86Kernel::isoOpenFile(const std::string &name, uint16_t flags, uint16_t *handle) {
	if ((flags & 0x0f) == 1) { setErr(5 /*DOSERR_ACCESS_DENIED*/); return false; }
	uint32_t pos = 0, size = 0;
	uint16_t date = 0, time = 0;
	if (!_iso.fileStat(name.c_str(), &pos, &size, &date, &time)) { setErr(ERR_FILE_NOT_FOUND); return false; }
	int slot = -1;
	for (int i = 3; i < 32; i++) if (!_sft[i].used) { slot = i; break; }
	int h = -1;
	for (int i = 5; i < 32; i++) if (_handle[i] < 0) { h = i; break; }
	if (slot < 0 || h < 0) { setErr(ERR_TOO_MANY_OPEN); return false; }
	_sft[slot] = StjrSft{};
	_sft[slot].used = true;
	_sft[slot].iso = true;
	_sft[slot].isoBegin = pos;
	_sft[slot].size = size;
	_sft[slot].attr = 0x21;              // ARCHIVE | READ_ONLY
	_sft[slot].date = date;
	_sft[slot].time = time;
	_sft[slot].drive = 0xFF;
	_sft[slot].name = name;
	_handle[h] = slot;
	*handle = (uint16_t)h;
	pspSetFileHandle((uint8_t)h, (uint8_t)slot);
	if (getenv("STJR_DEBUG")) fprintf(stderr, "[isoopen] h=%d slot=%d name=[%s] pos=%u size=%u\n",
	                                  h, slot, name.c_str(), pos, size);
	return true;
}

bool Stjr86Kernel::findFirst(Stjr86Cpu &cpu, bool next) {
	uint32_t dta = ptLin(_dta);
	if (!next) {
		std::string name = guestStr(segOff(cpu.r.ds, cpu.r.dx));
		uint8_t clAttr = (uint8_t)(cpu.r.cx & 0xff);
		// DOS_FindFirst (dos_files.cpp:303): a trailing backslash is rejected before the DTA is
		// touched -- except for "X:\" with attr == DOS_ATTR_VOLUME (volume label lookup).
		if (!name.empty() && name[name.size() - 1] == '\\' &&
		    !(name.size() > 2 && name[name.size() - 2] == ':' && clAttr == 0x08)) {
			setErr(ERR_NO_MORE_FILES); return false;
		}
		// DOS_MakeName() has to succeed before DOS_DTA::SetupSearch is ever called; it fails on
		// an empty/leading-space name (FILE_NOT_FOUND) or an unmounted drive / illegal character
		// (PATH_NOT_FOUND).  It folds '/' to '\\', upper-cases, drops separators/spaces.
		uint8_t drv0 = _curDrive;
		if (name.size() >= 2 && name[1] == ':') drv0 = (uint8_t)((name[0] | 0x20) - 'a');
		if (drv0 >= 26 || (drv0 != 2 && drv0 != 3)) { setErr(ERR_PATH_NOT_FOUND); return false; }
		std::string full = canonName(name);
		if (full.empty()) return false;              // error already set by canonName
		// Split the canonical name into directory + pattern at the last backslash.
		size_t last = full.rfind('\\');
		std::string dir = (last == std::string::npos) ? "" : full.substr(0, last);
		std::string pattern = (last == std::string::npos) ? full : full.substr(last + 1);

		// DOS_DTA::SetupSearch(drive, attr, pattern)
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[findfirst] dta=%04X:%04X name=[%s] full=[%s] dir=[%s] pat=[%s] drv=%u attr=%02X\n",
		                                  (uint16_t)(_dta >> 16), (uint16_t)_dta, name.c_str(), full.c_str(), dir.c_str(), pattern.c_str(), drv0, cpu.r.cx & 0x1f);
		// DOS_DTA::SetupSearch
		cpu.writeMem8(dta + 0, drv0);                                // sdrive: C: == 2 (A:=0, B:=1, ...)
		for (int i = 0; i < 8; i++) cpu.writeMem8(dta + 1 + i, ' ');
		for (int i = 0; i < 3; i++) cpu.writeMem8(dta + 9 + i, ' ');
		std::string nm = pattern, ext;
		size_t dp = pattern.find('.');   // DOSBox uses strchr(): the FIRST dot splits name/ext
		if (dp != std::string::npos) { nm = pattern.substr(0, dp); ext = pattern.substr(dp + 1); }
		if (nm.size() > 8) nm.resize(8);
		if (ext.size() > 3) ext.resize(3);
		for (size_t i = 0; i < nm.size(); i++) cpu.writeMem8(dta + 1 + (int)i, (uint8_t)nm[i]);
		for (size_t i = 0; i < ext.size(); i++) cpu.writeMem8(dta + 9 + (int)i, (uint8_t)ext[i]);
		cpu.writeMem8(dta + 12, clAttr);   // SetupSearch: sSave(sDTA,sattr) -- the CL byte verbatim

		// D: is DOSBox's ISO 9660 drive (isoDrive), not a host directory
		if (drv0 == 3) {
			_findList.clear(); _findPos = 0; _isoIter = -1;
			if (!_iso.ready()) { setErr(ERR_PATH_NOT_FOUND); return false; }   // drive not mounted
			return findFirstIso(cpu, dir, dta);
		}

		_isoIter = -1;
		_findHostDir = dir.empty() ? (_root + _cwd) : hostPathOf(dir);
		_findList.clear(); _findPos = 0;
		DIR *d = opendir(_findHostDir.c_str());
		if (!d) { setErr(ERR_PATH_NOT_FOUND); return false; }
		cpu.writeMem8(dta + 13, 0); cpu.writeMem8(dta + 14, 0);   // localDrive: dta.SetDirID(id), id 0
		std::set<std::string> taken;
		struct dirent *de;
		while ((de = readdir(d))) {
			std::string org = de->d_name;
			if (org == "." || org == "..") continue;
			FindEnt e;
			e.orgname = org;
			makeShortName(org, e.shortname, taken);
			struct stat st;
			e.isDir = (stat((_findHostDir + "/" + org).c_str(), &st) == 0) && (st.st_mode & S_IFDIR);
			_findList.push_back(e);
		}
		closedir(d);
		// DOS_Drive_Cache default sort DIRALPHABETICAL: directories first, then by name
		std::stable_sort(_findList.begin(), _findList.end(),
		                 [](const FindEnt &a, const FindEnt &b) {
			                 if (a.isDir != b.isDir) return a.isDir > b.isDir;
			                 return a.shortname < b.shortname;
		                 });
	}

	// DOS_FindNext(): Drives[dta.GetSearchDrive()] -- sdrive == 3 is the ISO drive
	if (cpu.readMem8(dta + 0) == 3) {
		if (!_iso.ready()) { setErr(ERR_PATH_NOT_FOUND); return false; }
		return findNextIso(cpu, dta);
	}

	// ---- localDrive::FindNext ----
	uint8_t sattr = cpu.readMem8(dta + 12);
	char pat[13];
	for (int i = 0; i < 8; i++) pat[i] = (char)cpu.readMem8(dta + 1 + i);
	pat[8] = '.';
	for (int i = 0; i < 3; i++) pat[9 + i] = (char)cpu.readMem8(dta + 9 + i);
	pat[12] = 0;
	for (; _findPos < _findList.size(); _findPos++) {
		const FindEnt &e = _findList[_findPos];
		if (!wildFileCmp(e.shortname.c_str(), pat)) continue;
		std::string host = _findHostDir + "/" + e.orgname;
		struct stat st;
		if (stat(host.c_str(), &st) != 0) continue;
		uint8_t findAttr = (st.st_mode & S_IFDIR) ? 0x10 : 0x20;
		if (~sattr & findAttr & (0x10 | 0x02 | 0x04)) continue;
		// localDrive::FindNext()'s `char find_name[DOS_NAMELENGTH_ASCII]` -- see
		// dtaSetResult(): 13 raw bytes, tail stale from the previous result.
		// (drive_local.cpp:274 has no find_name[0] = 0, unlike drive_iso.cpp:306.)
		static char find_name[13];
		if (strlen(e.shortname.c_str()) < 13) strcpy(find_name, e.shortname.c_str());
		for (int i = 0; i < 13; i++) cpu.writeMem8(dta + 30 + i, (uint8_t)find_name[i]);
		struct tm *tm = localtime(&st.st_mtime);
		uint16_t date = tm ? (uint16_t)((((tm->tm_year + 1900 - 1980) & 0x7f) << 9) |
		                               (((tm->tm_mon + 1) & 0x3f) << 5) | (tm->tm_mday & 0x1f)) : 4;
		uint16_t time = tm ? (uint16_t)(((tm->tm_hour & 0x1f) << 11) | ((tm->tm_min & 0x3f) << 5) |
		                                ((tm->tm_sec / 2) & 0x1f)) : 6;
		uint32_t size = (uint32_t)st.st_size;
		cpu.writeMem8(dta + 21, findAttr);
		cpu.writeMem8(dta + 22, (uint8_t)(time & 0xFF));  cpu.writeMem8(dta + 23, (uint8_t)(time >> 8));
		cpu.writeMem8(dta + 24, (uint8_t)(date & 0xFF));  cpu.writeMem8(dta + 25, (uint8_t)(date >> 8));
		for (int i = 0; i < 4; i++) cpu.writeMem8(dta + 26 + i, (uint8_t)((size >> (8 * i)) & 0xFF));
		_findPos++;
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[find] next: [%s] size=%u attr=%02X\n", e.shortname.c_str(), size, findAttr);
		return true;
	}
	setErr(ERR_NO_MORE_FILES);
	return false;
}

// ---------------------------------------------------------------- MCB chain
void Stjr86Kernel::compressMemory() {
	uint16_t s = _firstMCB;
	for (int guard = 0; guard < 256; guard++) {
		if (mcbType(s) != 'M') break;
		uint16_t size = mcbSize(s);
		uint16_t nx = (uint16_t)(s + size + 1);
		if (mcbPsp(s) == MCB_FREE && mcbPsp(nx) == MCB_FREE) {
			setMcbSize(s, (uint16_t)(size + mcbSize(nx) + 1));
			setMcbType(s, mcbType(nx));
		} else {
			s = nx;
		}
	}
}

bool Stjr86Kernel::allocMemory(uint16 *segout, uint16 *blocks) {
	compressMemory();
	uint16 bigsize = 0, memstrat = _memStrat, mcb_segment = _firstMCB;
	uint16 found_seg = 0, found_size = 0;
	for (int guard = 0; guard < 512; guard++) {
		char t = mcbType(mcb_segment);
		if (t != 'M' && t != 'Z') break;
		if (mcbPsp(mcb_segment) == MCB_FREE) {
			uint16 bs = mcbSize(mcb_segment);
			if (bs < *blocks) {
				if (bigsize < bs) bigsize = bs;
			} else if (bs == *blocks && ((memstrat & 0x3F) < 2)) {
				setMcbPsp(mcb_segment, _psp);
				*segout = (uint16)(mcb_segment + 1);
				return true;
			} else {
				switch (memstrat & 0x3F) {
				case 0: {
					uint16 nx = (uint16_t)(mcb_segment + *blocks + 1);
					setMcbPsp(nx, MCB_FREE);
					setMcbType(nx, mcbType(mcb_segment));
					setMcbSize(nx, (uint16_t)(bs - *blocks - 1));
					setMcbSize(mcb_segment, *blocks);
					setMcbType(mcb_segment, 'M');
					setMcbPsp(mcb_segment, _psp);
					for (int i = 0; i < 8; i++)
						wr8(mcb_segment * 16u + 8 + i, rd8((uint32_t)(_psp - 1) * 16u + 8 + i));
					*segout = (uint16)(mcb_segment + 1);
					return true;
				}
				case 1:
					if (found_size == 0 || bs < found_size) { found_seg = mcb_segment; found_size = bs; }
					break;
				default:
					found_seg = mcb_segment; found_size = bs;
					break;
				}
			}
		}
		if (mcbType(mcb_segment) == 'Z') {
			if (found_seg) {
				if ((memstrat & 0x3F) == 1) {
					uint16 nx = (uint16_t)(found_seg + *blocks + 1);
					setMcbPsp(nx, MCB_FREE);
					setMcbType(nx, mcbType(found_seg));
					setMcbSize(nx, (uint16_t)(found_size - *blocks - 1));
					setMcbSize(found_seg, *blocks);
					setMcbType(found_seg, 'M');
					setMcbPsp(found_seg, _psp);
					*segout = (uint16)(found_seg + 1);
					return true;
				}
				*segout = (uint16)(found_seg + 1 + found_size - *blocks);
				uint16 nm = (uint16_t)(*segout - 1);
				setMcbSize(nm, *blocks);
				setMcbType(nm, mcbType(found_seg));
				setMcbPsp(nm, _psp);
				setMcbSize(found_seg, (uint16_t)(found_size - *blocks - 1));
				setMcbPsp(found_seg, MCB_FREE);
				setMcbType(found_seg, 'M');
				return true;
			}
			*blocks = bigsize;
			setErr(ERR_INSUFFICIENT_MEMORY);
			return false;
		}
		mcb_segment = (uint16)(mcb_segment + mcbSize(mcb_segment) + 1);
	}
	setErr(ERR_INSUFFICIENT_MEMORY);
	return false;
}

bool Stjr86Kernel::resizeMemory(uint16 segment, uint16 *blocks) {
	uint16 ms = (uint16_t)(segment - 1);
	char t = mcbType(ms);
	if (t != 'M' && t != 'Z') { setErr(ERR_MCB_DESTROYED); return false; }
	compressMemory();
	uint16 total = mcbSize(ms);
	uint16 nxt = (uint16_t)(segment + total);
	if (*blocks <= total) {
		if (*blocks == total) return true;
		uint16 nn = (uint16_t)(segment + *blocks);
		setMcbSize(ms, *blocks);
		setMcbType(nn, t);
		setMcbSize(nn, (uint16_t)(total - *blocks - 1));
		setMcbPsp(nn, MCB_FREE);
		setMcbPsp(ms, _psp);
		if (t == 'Z') setMcbType(ms, 'M');
		return true;
	}
	if (t != 'Z' && mcbPsp(nxt) == MCB_FREE) total = (uint16)(total + mcbSize(nxt) + 1);
	if (*blocks < total) {
		if (mcbType(ms) != 'Z') setMcbType(ms, mcbType(nxt));
		setMcbSize(ms, *blocks);
		nxt = (uint16)(segment + *blocks);
		setMcbSize(nxt, (uint16_t)(total - *blocks - 1));
		setMcbType(nxt, mcbType(ms));
		setMcbPsp(nxt, MCB_FREE);
		setMcbType(ms, 'M');
		setMcbPsp(ms, _psp);
		return true;
	}
	if (mcbPsp(nxt) == MCB_FREE && mcbType(ms) != 'Z') setMcbType(ms, mcbType(nxt));
	setMcbSize(ms, total);
	setMcbPsp(ms, _psp);
	if (*blocks == total) return true;
	*blocks = total;
	setErr(ERR_INSUFFICIENT_MEMORY);
	return false;
}

bool Stjr86Kernel::freeMemory(uint16 segment) {
	if (segment < DOS_MEM_START + 1) { setErr(ERR_INVALID_DATA); return false; }
	uint16 ms = (uint16_t)(segment - 1);
	char t = mcbType(ms);
	if (t != 'M' && t != 'Z') { setErr(ERR_INVALID_DATA); return false; }
	setMcbPsp(ms, MCB_FREE);
	return true;
}

// -------------------------------------------------------- MZ loader (P8 boot)
//
// Mirrors DOSBox's DOS_Execute (src/dos/dos_execute.cpp:257..523) for the
// MZ EXE + LOADNGO path. Builds the MCB chain in RAM matching the layout DOS
// produces on a stock PC-DOS boot (DOS-reserved MCB at 0x0117 / 0x012A, DOS-
// dummy at 0x016F, free 4 at 0x0171, locked 16 at 0x0176), then allocates
// env + PSP+load exactly as DOSBox does. The env block content matches the
// reference snapshot (PATH=Z:\, COMSPEC=Z:\COMMAND.COM, BLASTER=A220 I7 D1 H5
// T6) so INT 21h AH=4E/AH=2Ch/etc. reads from the env see the same bytes the
// golden windows saw. The canonicalized name appended after the env strings
// is what DOS_PSP::SetCommandTail/MakeEnv writes -- the path used to launch
// the program (typically the GOG install path on a real user's machine).
//
// After bootExe returns true, the CPU is at the program's first instruction.
// Caller is responsible for installing interruptHook / portHook to route
// INT 21h / INT 10h / etc. through the kernel.
bool Stjr86Kernel::bootExe(Stjr86Cpu *cpu, const std::string &exePath,
                           const std::string &canonName,
                           const std::string &cmdtail, bool dbg)
{
	_cpu = cpu;

	// 1. Zero-fill low 640 KB so the MCB chain / PSP / image start clean.
	//    (VGA A0000+ is handled by StjrVga; we don't touch it here.)
	if (dbg) fprintf(stderr, "[boot] zero-filling low 640 KB\n");
	for (uint32_t a = 0; a < 0xA0000; a++) wr8(a, 0);

	// 2. Read 64-byte MZ header. Validate 'MZ' signature.
	if (dbg) fprintf(stderr, "[boot] fopen(%s)\n", exePath.c_str());
	FILE *f = fopen(exePath.c_str(), "rb");
	if (!f) { setErr(ERR_FILE_NOT_FOUND); return false; }
	uint8_t hdr[64];
	if (fread(hdr, 1, 64, f) != 64) { if (dbg) fprintf(stderr, "[boot] MZ header short read\n"); fclose(f); setErr(ERR_FORMAT_INVALID); return false; }
	auto rd16le = [](const uint8_t *p) -> uint16_t { return (uint16_t)(p[0] | (p[1] << 8)); };
	if (hdr[0] != 'M' || hdr[1] != 'Z') { if (dbg) fprintf(stderr, "[boot] not MZ signature: %02X %02X\n", hdr[0], hdr[1]); fclose(f); setErr(ERR_FORMAT_INVALID); return false; }
	// DOSBox EXE_Header layout (dos_inc.h, Bit16u fields at byte offsets):
	//   0 signature, 2 bytes_in_last_page, 4 blocks_in_file (pages), 6 relocated_items,
	//   8 size_of_header (paragraphs), 10 min_memory_size, 12 max_memory_size,
	//  14 initial_stack_pointer, 16 initial_ip, 18 checksum,
	//  20 initial_stack_segment, 22 initial_code_segment, 24 relocation_pointer
	uint16_t head_lastSize    = rd16le(hdr +  2);
	uint16_t head_pages       = rd16le(hdr +  4);
	uint16_t head_relocs      = rd16le(hdr +  6);
	uint16_t head_headersize  = rd16le(hdr +  8);
	uint16_t head_minmemory   = rd16le(hdr + 10);
	uint16_t head_maxmemory   = rd16le(hdr + 12);
	uint16_t head_initSS      = rd16le(hdr + 14);   // DOSBox struct field initSS at byte 14
	uint16_t head_initSP      = rd16le(hdr + 16);   // initSP at byte 16
	uint16_t head_initIP      = rd16le(hdr + 20);   // initIP at byte 20 (after checksum at 18)
	uint16_t head_initCS      = rd16le(hdr + 22);   // initCS at byte 22
	uint16_t head_reloctable  = rd16le(hdr + 24);
	(void)head_lastSize;
	if (dbg) fprintf(stderr, "[boot] MZ OK hdr=%u pages=%u relocs=%u min=%u max=%u sp=%04X ip=%04X ss=%04X cs=%04X\n",
	                 head_headersize, head_pages, head_relocs, head_minmemory, head_maxmemory,
	                 head_initSP, head_initIP, head_initSS, head_initCS);

	head_pages &= 0x07ff;     // DOSBox: mask to 1 MB limit (matches TC3 IDE fix-up)
	uint32_t headersize = (uint32_t)head_headersize * 16;
	uint32_t imagesize  = (uint32_t)head_pages * 512 - headersize;
	if (imagesize + headersize < 512) imagesize = 512 - headersize;

	// 3. Seed MCB chain in RAM matching DOSBox's post-CONFIG.SYS / pre-EXEC layout.
	//    Source of truth: walking the chain in exe4.ram.
	_firstMCB = 0x0117;
	_dataSeg  = 0x0118;
	auto mcbWrite = [&](uint16_t mcbseg, char type, uint16_t psp, uint16_t size) {
		setMcbType(mcbseg, type);
		setMcbPsp(mcbseg, psp);
		setMcbSize(mcbseg, size);
	};
	mcbWrite(0x0117, 'M', 0x0118,  18);   // DOS data segment (matches exe4.ram)
	mcbWrite(0x012A, 'M', 0x0118,  68);   // DOS buffers (matches exe4.ram)
	mcbWrite(0x016F, 'M', MCB_DOS,  1);   // DOSBox dummy device MCB
	mcbWrite(0x0171, 'M', MCB_FREE, 4);   // DOSBox temp/free MCB
	mcbWrite(0x0176, 'M', 0x0040,  16);   // loadfix-style lock MCB
	mcbWrite(0x0187, 'M', MCB_FREE,  9);  // env block, owner fixed up after PSP alloc
	mcbWrite(0x0191, 'Z', MCB_FREE, 40557); // PSP+load, owner fixed up after; size matches exe4

	// 4. Build env contents. MakeEnv copies parent env (we hard-code to the reference
	//    snapshot's parent env) + double-null + \x01\x00 + canonical name + \0.
	//    Reference: "PATH=Z:\\" "COMSPEC=Z:\\COMMAND.COM" "BLASTER=A220 I7 D1 H5 T6"
	//    "\\0" "\\x01\\0" "C:\\TREK2\\TREKJR.EXE" "\\0"
	auto envPutStr = [&](uint32_t &off, const char *s) {
		uint32_t base = ((uint32_t)_env) << 4;
		while (*s) { wr8(base + off, (uint8_t)*s); off++; s++; }
		wr8(base + off, 0); off++;
	};
	uint32_t envoff = 0;
	envPutStr(envoff, "PATH=Z:\\");
	envPutStr(envoff, "COMSPEC=Z:\\COMMAND.COM");
	envPutStr(envoff, "BLASTER=A220 I7 D1 H5 T6");
	wr8(((uint32_t)_env << 4) + envoff, 0); envoff++;     // double-null terminator (second \0)
	wr8(((uint32_t)_env << 4) + envoff, 1); envoff++;     // MakeEnv writes \x01\x00
	wr8(((uint32_t)_env << 4) + envoff, 0); envoff++;
	// Canonicalized name: the path COMMAND.COM used to launch the program.
	// The caller passes this explicitly so the env block matches what DOSBox
	// would have written (e.g. "C:\\TREK2\\TREKJR.EXE").
	envPutStr(envoff, canonName.c_str());
	// Pad the env block to its full allocated size (9 paragraphs = 144 bytes).
	// Already zero-filled by the boot-time zero loop, so nothing more to do.

	// 4b. Populate IVT with DOSBox's default values (so kernel.interrupt() sees
	//     ivtSegment(vec) >= 0xC000 for ROM/callback handlers and services them
	//     internally; RAM-targeted handlers also get an IRET stub at their linear
	//     target so the CPU follows them cleanly without hitting zero-filled RAM).
	//     Source of truth: walking the IVT in exe4.ram (DOSBox 0.74-3 stock boot).
	struct IvEntry { uint16_t seg; uint16_t off; };
	static const IvEntry IVT[256] = {
#include "stjr86ivt.h"
	};
	for (int v = 0; v < 256; v++) {
		wr16((uint32_t)v * 4,     IVT[v].off);
		wr16((uint32_t)v * 4 + 2, IVT[v].seg);
		// For RAM-targeted handlers (seg < 0xC000), put an IRET stub at the target.
		// These are DOSBox's NUL/dummy handlers; in the snapshot they go through
		// the DOSBox callback trampoline, which is invisible to the guest stream.
		if (IVT[v].seg < 0xC000 && IVT[v].seg != 0) {
			uint32_t tlin = ((uint32_t)IVT[v].seg << 4) + IVT[v].off;
			wr8(tlin, 0xCF);   // IRET
		}
	}

	// 4b. Re-install the BIOS Data Area (BDA) at 0040:0..0040:4FF.  In DOSBox
	// the BIOS sets this up before DOS starts; our zero-fill wiped it, so the
	// keyboard ring head/tail/flags are 0 -- the BIOS INT 09 trampoline then
	// can't add keys.  Re-run kbd.reset() to restore the BIOS defaults (head=
	// tail=start=0x1e, end=0x3e, flags3=0x10 (enhanced), leds=0x10).  This is
	// needed for live keyboard input (M4); golden replay is unaffected because
	// the r7/r6 windows begin at a RAM snapshot whose BDA already has these
	// values, and boot3 verifies r4 boot replay (which begins with a fresh
	// snapshot too).
	_kbd.attach(_cpu);
	_kbd.reset();

	// 5. Build PSP at _psp. Mirror DOS_PSP::MakeNew + SetupPSP + SetupCMDLine.
	uint32_t pspLin = ((uint32_t)_psp) << 4;
	// MakeNew clears 0x100 bytes (already zero from the boot-time zero loop).
	// next_seg (top of allocated block) = psp + size = 0x0192 + 40557 = 0x9FFF
	wr16(pspLin + 0x02, (uint16_t)(_psp + 40557));
	wr8 (pspLin + 0x00, 0xCD); wr8(pspLin + 0x01, 0x20);   // int 20h (exit)
	wr8 (pspLin + 0x04, 0xEA);                              // far call (cpm entry decoy)
	wr32(pspLin + 0x06, 0xDEADFFFF);                        // cpm_entry
	wr8 (pspLin + 0x0A, 0xCD); wr8(pspLin + 0x0B, 0x21); wr8(pspLin + 0x0C, 0xCB);
	//   int 21h ; retf  -- DOS service entry
	// parent PSP at 0x0A: 0 -- DOSBox leaves 0 here in some builds; reference exe4.ram
	// shows 0x002c = 44 -> "parent_psp" at offset 0x0A. Looking at exe4.ram PSP bytes
	// 0x10-0x11 = 00 00 = parent = 0 (no parent recorded). Use 0.
	// PSP+0x2C: env segment
	wr16(pspLin + 0x2C, _env);
	// PSP+0x18..0x1F: job file table -- mirror the reference: 01 01 01 00 02
	wr8(pspLin + 0x18, 1); wr8(pspLin + 0x19, 1); wr8(pspLin + 0x1A, 1);
	wr8(pspLin + 0x1B, 0); wr8(pspLin + 0x1C, 2);
	//   +0x1D..0x1F = 0xFF FF FF (unused slots -- DOSBox uses 0xFF for empty)
	wr8(pspLin + 0x1D, 0xFF); wr8(pspLin + 0x1E, 0xFF); wr8(pspLin + 0x1F, 0xFF);
	// PSP+0x2E: SSP saved on INT 21h -- MakeNew writes 0; we leave 0.
	// PSP+0x50..0x57: INT 21h save area -- MakeNew writes 0; leave.
	//   Looking at exe4.ram at PSP+0x50 (linear 0x1970): `cd 21 cb 00 ... 20 20 20 ...`
	//   That's the FCB area actually; FCB1 at 0x5C..0x6B, FCB2 at 0x6C..0x7B.
	//   DOSBox's MakeNew leaves them zero except FCB1[0]=0 and FCB2[0]=0.
	//   Reference shows 20h padding (spaces) -- those come from DOS_Box's FCB init.
	//   We'll match the reference exactly by writing spaces where they appear.
	//   FCB1: byte 0 drive = 0, then 8 char + 3 ext + ... -- DOSBox MakeNew: 0
	//   exe4.ram PSP+0x5C (linear 0x197C): 20 20 20 20 20 20 20 20 00 00 00 ... 20 20 ...
	//   That's not zeros -- it's spaces. Let me just match it.
	for (int i = 0x50; i < 0x80; i++) {
		// Reference bytes at PSP+0x50..0x7F in exe4.ram -- we'll hard-code that 48-byte pattern.
		// 0x50: cd 21 cb 00 00 00 00 00 00 00 00 20 20 20 20 20
		// 0x60: 20 20 20 20 20 20 20 20 00 00 00 00 20 20 20 20
		// 0x70: 20 20 20 20 20 20 20 20 00 00 00 00 00 00 00 00
		// 0x80 is command tail (handled separately)
		// For simplicity, we'll write the pattern from exe4.ram verbatim below.
	}
	static const uint8_t pspTail48[48] = {
		0xcd,0x21,0xcb,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x20,0x20,0x20,0x20,0x20,0x20,
		0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20, 0x00,0x00,0x00,0x00,0x20,0x20,0x20,0x20,
		0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00
	};
	for (int i = 0; i < 48; i++) wr8(pspLin + 0x50 + i, pspTail48[i]);
	// Command tail at PSP+0x80: first byte = length (0..127), then ASCII bytes.
	// DOSBox always writes 0x0D at PSP+0x81+length (carriage return terminator),
	// even for an empty tail. The program uses `lodsb` walking DS:0x80 to scan
	// the tail, so the 0x0D sentinel is observable. Match exe4.ram exactly:
	//   PSP+0x80 = 0x00 (length), PSP+0x81 = 0x0D (terminator).
	wr8(pspLin + 0x80, (uint8_t)cmdtail.size());
	for (size_t i = 0; i < cmdtail.size() && i < 127; i++) wr8(pspLin + 0x81 + i, (uint8_t)cmdtail[i]);
	wr8(pspLin + 0x81 + cmdtail.size(), 0x0D);

	// 6. Fix up env MCB and PSP MCB owners to _psp (SetupPSP does this).
	setMcbPsp(_env - 1, _psp);
	setMcbPsp(_psp - 1, _psp);
	// DOS_MCB::SetFileName("TREKJR"). Use the basename of canonName, uppercased, 8 chars.
	{
		std::string base = canonName;
		size_t slash = base.find_last_of("\\\\/");
		if (slash != std::string::npos) base = base.substr(slash + 1);
		size_t dot = base.find_last_of('.');
		if (dot != std::string::npos) base = base.substr(0, dot);
		for (char &c : base) if (c >= 'a' && c <= 'z') c = (char)(c - 32);
		base.resize(8, ' ');
		uint32_t nameLin = ((uint32_t)(_psp - 1) << 4) + 8;
		for (size_t i = 0; i < 8; i++) wr8(nameLin + i, (uint8_t)base[i]);
	}

	// 7. Load MZ image at loadseg = _psp + 16 = 0x01A2.
	uint16_t loadseg = (uint16_t)(_psp + 16);
	_imgLin = (uint32_t)loadseg << 4;
	_imgSize = imagesize;
	if (dbg) fprintf(stderr, "[boot] loading image at %04X (size %u)\n", loadseg, imagesize);
	fseek(f, headersize, SEEK_SET);
	uint32_t remaining = imagesize;
	uint32_t lin = (uint32_t)loadseg << 4;
	std::vector<uint8_t> buf(0x8000);
	while (remaining > 0) {
		uint32_t chunk = remaining > 0x8000 ? 0x8000 : remaining;
		size_t got = fread(buf.data(), 1, chunk, f);
		if (got == 0) break;       // EOF -- the file is smaller than the header predicts
		for (size_t i = 0; i < got; i++) wr8(lin + i, buf[i]);
		lin += (uint32_t)got;
		remaining -= (uint32_t)got;
		if (got < chunk) break;    // short final read -- mirror DOS_ReadFile behaviour
	}
	// 8. Relocate (head_relocs entries at file offset head_reloctable).
	if (head_relocs > 0) {
		fseek(f, head_reloctable, SEEK_SET);
		for (uint16_t i = 0; i < head_relocs; i++) {
			uint8_t ent[4];
			if (fread(ent, 1, 4, f) != 4) { fclose(f); setErr(ERR_FORMAT_INVALID); return false; }
			uint16_t off = rd16le(ent);
			uint16_t seg = rd16le(ent + 2);
			uint32_t addr = ((uint32_t)(seg + loadseg) << 4) + off;
			wr16(addr, (uint16_t)(rd16(addr) + loadseg));
		}
	}
	fclose(f);

	// 9. Set DOS state: current PSP, DTA, IVT for the program.
	// DOSBox: dos.dta(RealMake(pspseg, 0x80)) -- a PACKED seg:off RealPt, not a
	// linear address.  (INT 21h AH=2Fh Get DTA returns ES=seg, BX=off; with a
	// linear value here the game's save/restore-DTA around FindFirst/FindNext
	// installed DTA 0000:19A0 and every later FCA open/read/close went wild.)
	_dta = ((uint32_t)_psp << 16) | 0x80;

	// 10. Set CPU regs to the program's first-instruction state.
	uint16_t cs = (uint16_t)(loadseg + head_initCS);
	uint16_t ip = head_initIP;
	uint16_t ss = (uint16_t)(loadseg + head_initSS);
	uint16_t sp = head_initSP;
	cpu->r.cs = cs; cpu->ip = ip;
	cpu->r.ds = _psp; cpu->r.es = _psp;
	cpu->r.ss = ss;   cpu->r.sp = sp;
	cpu->r.ax = 0;    cpu->r.bx = 0;   cpu->r.cx = 0x00FF;
	cpu->r.dx = _psp;
	cpu->r.si = ip;   cpu->r.di = sp;  cpu->r.bp = 0x91C;
	cpu->setFlag(Stjr86Cpu::fIF, true);
	cpu->setFlag(Stjr86Cpu::fCF, false);
	cpu->setFlag(Stjr86Cpu::fPF, false);
	cpu->setFlag(Stjr86Cpu::fAF, false);
	cpu->setFlag(Stjr86Cpu::fZF, false);
	cpu->setFlag(Stjr86Cpu::fSF, false);
	cpu->setFlag(Stjr86Cpu::fTF, false);
	cpu->setFlag(Stjr86Cpu::fOF, false);
	cpu->setFlag(Stjr86Cpu::fDF, false);
	cpu->setFlag(Stjr86Cpu::fIF, true);

	if (dbg) fprintf(stderr, "[boot] OK: CS=%04X:%04X DS=ES=%04X SS:SP=%04X:%04X "
	                         "PSP=%04X ENV=%04X LOAD=%04X image=%u\n",
	                 cs, ip, _psp, ss, sp, _psp, _env, loadseg, imagesize);
	return true;
}

// ------------------------------------------------------------------ files
int Stjr86Kernel::handleOf(uint16_t h) {
	if (h >= 32) return -1;
	return _handle[h];
}

bool Stjr86Kernel::openFile(const std::string &name, uint16_t flags, uint16_t *handle) {
	if (driveOf(name) == 3) {                    // isoDrive::FileOpen (read-only)
		if (!_iso.ready()) { setErr(ERR_PATH_NOT_FOUND); return false; }
		// DOS_OpenFile hands the drive-relative name (DOS_MakeName output, drive letter
		// stripped, resolved against that drive's own cwd) to isoDrive::FileOpen.
		std::string full = canonName(name);
		if (full.empty()) return false;          // DOS_MakeName failed; error already set
		return isoOpenFile(full, flags, handle);
	}
	std::string host = hostPathOf(name);
	if (host.empty()) { setErr(ERR_PATH_NOT_FOUND); return false; }
	const char *mode = ((flags & 3) == 0) ? "rb" : (((flags & 3) == 1) ? "wb" : "r+b");
	FILE *f = fopen(host.c_str(), mode);
	if (!f) { setErr(ERR_FILE_NOT_FOUND); return false; }
	int slot = -1;
	for (int i = 3; i < 32; i++) if (!_sft[i].used) { slot = i; break; }
	int h = -1;
	for (int i = 5; i < 32; i++) if (_handle[i] < 0) { h = i; break; }
	if (slot < 0 || h < 0) { fclose(f); setErr(ERR_TOO_MANY_OPEN); return false; }
	_sft[slot] = StjrSft{};
	_sft[slot].used = true; _sft[slot].f = f; _sft[slot].hostPath = host;
	_sft[slot].name = name; _sft[slot].info = 0; _sft[slot].drive = 0xFF;
	struct stat st;
	if (stat(host.c_str(), &st) == 0) {
		_sft[slot].size = (uint32_t)st.st_size;
		struct tm *tm = localtime(&st.st_mtime);          // DOS_File::date/time (INT 21h AH=57)
		if (tm) {
			_sft[slot].date = (uint16_t)((((tm->tm_year + 1900 - 1980) & 0x7f) << 9) |
			                               (((tm->tm_mon + 1) & 0x3f) << 5) | (tm->tm_mday & 0x1f));
			_sft[slot].time = (uint16_t)(((tm->tm_hour & 0x1f) << 11) | ((tm->tm_min & 0x3f) << 5) |
			                              ((tm->tm_sec / 2) & 0x1f));
		}
	}
	_handle[h] = slot;
	*handle = (uint16_t)h;
	// DOS_PSP::SetFileHandle: DOSBox keeps the job file table inside the guest PSP.
	pspSetFileHandle((uint8_t)h, (uint8_t)slot);
	if (getenv("STJR_DEBUG")) fprintf(stderr, "[open] h=%d slot=%d name=[%s] host=[%s] size=%u\n",
	                                  h, slot, name.c_str(), host.c_str(), _sft[slot].size);
	return true;
}

// DOS_CreateFile() (dos_files.cpp:462): INT 21h AH=3Ch create-or-truncate.
// Its failure code comes from the static PathExists() helper (line 447): it takes
// the directory part of the *canonical* name (no backslash at all -> "exists") and
// tests that with the drive's TestDir().
bool Stjr86Kernel::createFile(const std::string &name, uint16_t attr, uint16_t *handle) {
	// DOSBox first does: if (DOS_FindDevice(name) != DOS_DEVICES)
	//                        return DOS_OpenFile(name, OPEN_READ, entry);
	// (creating a device opens it).  Nothing here creates a device.
	std::string full = canonName(name);
	if (full.empty()) return false;                     // DOS_MakeName failed; error already set
	uint8_t drv = driveOf(name);
	int h = -1;
	for (int i = 5; i < 32; i++) if (_handle[i] < 0) { h = i; break; }
	if (h < 0) { setErr(ERR_TOO_MANY_OPEN); return false; }   // no free slot in Files[]
	*handle = (uint8_t)h;                                    // psp.FindFreeFileEntry()
	if (attr & 0x10) { setErr(5 /*DOSERR_ACCESS_DENIED*/); return false; }   // no directories

	// static PathExists(name): the directory part of the canonical name
	std::string dirpart;
	size_t last = full.rfind('\\');
	bool pathExists = (last == std::string::npos);
	if (!pathExists) {
		dirpart = full.substr(0, last);
		if (drv == 3) {
			std::string rel = dirpart;
			if (rel.size() >= 2 && rel[1] == ':') rel = rel.substr(2);
			uint16_t a = 0;
			pathExists = _iso.ready() && _iso.getAttr(rel.c_str(), &a) && (a & 0x10);
		} else {
			std::string hostdir = hostPathOf(dirpart);
			struct stat st;
			pathExists = !hostdir.empty() && stat(hostdir.c_str(), &st) == 0 && (st.st_mode & S_IFDIR);
		}
	}
	if (drv == 3) {          // isoDrive::FileCreate() always fails
		setErr(pathExists ? ERR_FILE_NOT_FOUND : ERR_PATH_NOT_FOUND);
		return false;
	}
	std::string host = hostPathOf(name);
	if (host.empty()) { setErr(ERR_PATH_NOT_FOUND); return false; }
	FILE *f = fopen(host.c_str(), "wb");
	if (!f) { setErr(pathExists ? ERR_FILE_NOT_FOUND : ERR_PATH_NOT_FOUND); return false; }
	int slot = -1;
	for (int i = 3; i < 32; i++) if (!_sft[i].used) { slot = i; break; }
	if (slot < 0) { fclose(f); setErr(ERR_TOO_MANY_OPEN); return false; }
	_sft[slot] = StjrSft{};
	_sft[slot].used = true; _sft[slot].f = f; _sft[slot].hostPath = host;
	_sft[slot].name = name; _sft[slot].info = 0; _sft[slot].drive = 0xFF;
	_sft[slot].attr = (uint16_t)(attr & 0x1f);
	_handle[h] = slot;
	pspSetFileHandle((uint8_t)h, (uint8_t)slot);
	if (getenv("STJR_DEBUG")) fprintf(stderr, "[create] h=%d slot=%d name=[%s] host=[%s]\n",
	                                  h, slot, name.c_str(), host.c_str());
	return true;
}

bool Stjr86Kernel::closeFile(uint16_t h) {
	int s = handleOf(h);
	if (s < 0 || !_sft[s].used) { setErr(ERR_INVALID_HANDLE); return false; }
	if (_sft[s].f) fclose(_sft[s].f);
	_sft[s] = StjrSft{};
	if (h < 32) { _handle[h] = -1; pspSetFileHandle((uint8_t)h, 0xFF); }   // DOS_PSP::SetFileHandle(h, 0xff)
	return true;
}

bool Stjr86Kernel::readFile(uint16_t h, uint32_t buf, uint16_t *count) {
	int s = handleOf(h);
	if (s < 0 || !_sft[s].used) { setErr(ERR_INVALID_HANDLE); return false; }
	// A file read whose destination lands inside the guest's own loaded .EXE image
	// destroys the program's code.  The guest computes that destination itself, so this
	// only ever fires once some earlier kernel answer has fed it a bogus address; print it
	// with the file name and let the emulator dump the instructions that led here.
	// Only a destination in a page the CPU has actually executed code from counts as a
	// clobber: the .EXE's own data/BSS is inside the image range as well.
	if (g_imgWatch && _imgSize && buf >= _imgLin && buf < _imgLin + _imgSize &&
	    g_execPage[buf >> 12]) {
		fprintf(stderr, "[read-clobber] h=%u name=[%s] count=%u -> linear %05X lands in EXECUTED code of image %05X..%05X | AX=%04X BX=%04X CX=%04X DX=%04X DS=%04X ES=%04X SS=%04X SP=%04X CS=%04X IP=%04X FS=%04X GS=%04X\n",
		        (unsigned)h, _sft[s].name.c_str(), (unsigned)*count, buf, _imgLin, _imgLin + _imgSize,
		        _cpu->r.ax, _cpu->r.bx, _cpu->r.cx, _cpu->r.dx, _cpu->r.ds, _cpu->r.es, _cpu->r.ss,
		        _cpu->r.sp, _cpu->r.cs, (uint16_t)_cpu->ip, _cpu->r.fs, _cpu->r.gs);
		g_readClobber = 1;
		// STJR86_RAMAT=<prefix>[:<hex CX>]: write a 1 MB RAM image and a register file in the
		// same format as the tracer DOSBox build (DOSBOX_SNAP_READCX), so the two machine
		// states at the very same DOS read can be diffed byte for byte.
		if (const char *ra = getenv("STJR86_RAMAT")) {
			static bool done = false;
			uint32_t wantCx = 0xFFFFFFFF;
			const char *colon = strchr(ra, ':');
			if (colon) wantCx = (uint32_t)strtoul(colon + 1, nullptr, 16);
			if (!done && (*count == wantCx || wantCx == 0xFFFFFFFF)) {
				done = true;
				char nm[512];
				int n = colon ? (int)(colon - ra) : (int)strlen(ra);
				snprintf(nm, sizeof(nm), "%.*s", n, ra);
				FILE *f = fopen((std::string(nm) + ".ram").c_str(), "wb");
				if (f) {
					for (uint32_t a = 0; a < 0x100000; a++) fputc(_cpu->readMem8(a), f);
					fclose(f);
				}
				f = fopen((std::string(nm) + ".regs").c_str(), "wt");
				if (f) {
					fprintf(f, "why=read-cx\n");
					fprintf(f, "CS=%04X IP=%04X SS=%04X SP=%04X DS=%04X ES=%04X FS=%04X GS=%04X\n",
					        _cpu->r.cs, (uint16_t)_cpu->ip, _cpu->r.ss, _cpu->r.sp, _cpu->r.ds, _cpu->r.es,
					        _cpu->r.fs, _cpu->r.gs);
					fprintf(f, "AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X FL=%04X\n",
					        _cpu->r.ax, _cpu->r.bx, _cpu->r.cx, _cpu->r.dx, _cpu->r.si, _cpu->r.di,
					        _cpu->r.bp, _cpu->flags);
					fprintf(f, "seq=%llu\n", (unsigned long long)_cpu->traceSeq);
					fclose(f);
				}
				fprintf(stderr, "[ramat] wrote %s.ram at read of %u bytes (handle %u)\n", nm, (unsigned)*count, (unsigned)h);
			}
		}
	}
	if (_sft[s].iso) {                                 // isoFile::Read(): clamp to fileEnd, sector copy
		uint16_t n = *count;
		if (_sft[s].offset + n > _sft[s].size) n = (uint16_t)(_sft[s].size - _sft[s].offset);
		std::vector<uint8_t> tmp(n);
		uint32_t got = n;
		if (n) _iso.readBytes(_sft[s].isoBegin + _sft[s].offset, tmp.data(), got);
		for (uint32_t i = 0; i < got; i++) wr8(buf + i, tmp[i]);
		_sft[s].offset += got;
		*count = (uint16_t)got;
		return true;
	}
	if (!_sft[s].f) { *count = 0; return true; }        // CON: nothing buffered yet
	uint16_t n = *count;
	std::vector<uint8_t> tmp(n);
	size_t got = n ? fread(tmp.data(), 1, n, _sft[s].f) : 0;
	for (size_t i = 0; i < got; i++) wr8(buf + i, tmp[i]);
	_sft[s].offset += (uint32_t)got;
	*count = (uint16_t)got;
	return true;
}

bool Stjr86Kernel::writeFile(uint16_t h, uint32_t buf, uint16_t *count) {
	int s = handleOf(h);
	if (getenv("STJR_DEBUG")) fprintf(stderr, "[write] h=%u s=%d used=%d iso=%d\n", (unsigned)h, s,
	                                  (s >= 0 && s < 32 && _sft[s].used) ? 1 : 0, (s >= 0 && s < 32) ? (_sft[s].iso ? 1 : 0) : -1);
	if (s < 0 || !_sft[s].used) { setErr(ERR_INVALID_HANDLE); return false; }
	if (_sft[s].iso) {          // isoFile::Write() always fails; DOS_WriteFile leaves *amount alone
		setErr(1);              // INT 21h AH=40 failure path reports AX=1
		return false;
	}
	uint16_t n = *count;
	if (!_sft[s].f) { _sft[s].offset += n; *count = n; return true; }   // CON: P3 screen layer
	std::vector<uint8_t> tmp(n);
	for (uint16_t i = 0; i < n; i++) tmp[i] = rd8(buf + i);
	size_t put = n ? fwrite(tmp.data(), 1, n, _sft[s].f) : 0;
	_sft[s].offset += (uint32_t)put;
	*count = (uint16_t)put;
	return true;
}

bool Stjr86Kernel::seekFile(uint16_t h, int32_t *pos, uint8_t kind, uint32_t *newpos) {
	int s = handleOf(h);
	if (s < 0 || !_sft[s].used) { setErr(ERR_INVALID_HANDLE); return false; }
	if (_sft[s].iso) {          // isoFile::Seek(): SET/CUR/END, out-of-range positions clamp to fileEnd
		uint32_t begin = _sft[s].isoBegin, end = begin + _sft[s].size;
		uint32_t p = (uint32_t)*pos;
		uint32_t fp = begin + _sft[s].offset;
		if (kind == 0) fp = begin + p;
		else if (kind == 1) fp += p;
		else fp = end + p;
		if (fp > end || fp < begin) fp = end;
		*newpos = fp - begin;
		_sft[s].offset = *newpos;
		return true;
	}
	if (!_sft[s].f) { setErr(ERR_INVALID_HANDLE); return false; }
	int base = kind == 0 ? SEEK_SET : (kind == 1 ? SEEK_CUR : SEEK_END);
	if (fseek(_sft[s].f, *pos, base) != 0) return false;
	*newpos = (uint32_t)ftell(_sft[s].f);
	_sft[s].offset = *newpos;
	return true;
}

bool Stjr86Kernel::getFileAttr(const std::string &name, uint16_t *attr) {
	if (driveOf(name) == 3) {                        // isoDrive::GetFileAttr
		if (!_iso.ready()) { setErr(ERR_FILE_NOT_FOUND); return false; }
		std::string full = canonName(name);
		if (full.empty()) return false;
		if (!_iso.getAttr(full.c_str(), attr)) { setErr(ERR_FILE_NOT_FOUND); return false; }
		return true;
	}
	std::string host = hostPathOf(name);
	if (host.empty()) { setErr(ERR_FILE_NOT_FOUND); return false; }
	struct stat st;
	if (stat(host.c_str(), &st) != 0) { setErr(ERR_FILE_NOT_FOUND); return false; }
	uint16_t a = 0x20;
	if (!(st.st_mode & S_IWRITE)) a |= 0x01;
	if (S_ISDIR(st.st_mode)) a |= 0x10;
	*attr = a;
	return true;
}

uint16_t Stjr86Kernel::devInfo(uint16_t h) {
	int s = handleOf(h);
	return s < 0 ? 0xFFFF : _sft[s].info;
}

// ------------------------------------------------------------------ INT 21h
bool Stjr86Kernel::int21(Stjr86Cpu &cpu) {
	Reg16 &r = cpu.r;
	uint8_t ah = cpu.ah();
	_calls[0x21]++;
	// DOSBox DOS_21Handler entry: every function with AH < 0x6C except 50/51/62/64
	// first stores the caller's SS:(SP-18) into the current PSP's "user stack" field
	// at offset 0x2E (a far pointer).  The game reads it back, so the store matters.
	if (ah < 0x6C && ah != 0x50 && ah != 0x51 && ah != 0x62 && ah != 0x64) {
		uint32_t psp = segOff(_psp, 0x2E);
		wr16(psp, (uint16_t)(r.sp - 18));
		wr16(psp + 2, r.ss);
	}
	switch (ah) {
	case 0x00:	// DOS console input: AH=00/01/07/08 read a character.
	case 0x01:	//   AH=01 echoes (no-op in this text-mode model), 07/08 do not.
	case 0x07:	//   Read the next keystroke from the BIOS keyboard buffer (the CON
	case 0x08: {	//   device source, filled by INT 09 -> IRQ1_Handler).  AL=ASCII.
		// Non-blocking: if the buffer is empty return AL=0 so the caller re-polls;
		// injected keys supply the real characters (matches DOSBox CON ReadChar,
		// which ultimately reads the BIOS ring).  AH returned 0 for a plain char.
		uint16_t k = 0;
		if (_kbd.getKey(k)) { cpu.setAl((uint8_t)(k & 0xff)); cpu.setAh(0); }
		else cpu.setAl(0x0D);   // no key pending: real DOS blocks; return Enter so the
		                         // console-input caller proceeds rather than seeing NUL.
		return true;
	}
	case 0x30:	// Get DOS version (DOSBox: 5.00, OEM id 0xFF00 for AL=0)
		if (cpu.al() == 0) cpu.setBh(0xFF);
		else if (cpu.al() == 1) cpu.setBh(0x10);
		cpu.setAl(5); cpu.setAh(0);
		cpu.setBl(0); r.cx = 0x0000;
		return true;
	case 0x35:	// Get interrupt vector
		r.bx = rd16((uint32_t)cpu.al() * 4u);
		r.es = rd16((uint32_t)cpu.al() * 4u + 2);
		return true;
	case 0x25:	// Set interrupt vector
		wr16((uint32_t)cpu.al() * 4u, r.dx);
		wr16((uint32_t)cpu.al() * 4u + 2, _cpu->r.ds);
		return true;
	case 0x1A:	// Set DTA
		_dta = ((uint32_t)r.ds << 16) | r.dx;   // DOSBox stores a packed RealPt
		return true;
	case 0x2F:	// Get DTA
		r.es = (uint16_t)(_dta >> 16); r.bx = (uint16_t)_dta;
		return true;
	case 0x48: {	// Allocate memory
		uint16_t sz = r.bx, sg = 0;
		if (allocMemory(&sg, &sz)) { r.ax = sg; setCF(false); }
		else { r.ax = _errlevel; r.bx = sz; setCF(true); }
		return true;
	}
	case 0x49:	// Free memory
		if (freeMemory(r.es)) setCF(false);
		else { r.ax = _errlevel; setCF(true); }
		return true;
	case 0x4A: {	// Resize memory block
		uint16_t sz = r.bx;
		if (resizeMemory(r.es, &sz)) { r.ax = r.es; setCF(false); }
		else { r.ax = _errlevel; r.bx = sz; setCF(true); }
		return true;
	}
	case 0x58:	// Get/set allocation strategy
		if (cpu.al() == 0) r.ax = _memStrat;
		else _memStrat = r.bx;
		return true;
	case 0x3C: {	// Create / truncate file (DOS_CreateFile)
		std::string nm = guestStr(segOff(_cpu->r.ds, r.dx));
		uint16_t h;
		if (createFile(nm, r.cx, &h)) { r.ax = h; setCF(false); _openHandles.insert(h); }
		else { r.ax = _errlevel; setCF(true); }
		return true;
	}
	case 0x3D: {	// Open file (or the EMMXXXX0 EMS device)
		std::string nm = guestStr(segOff(_cpu->r.ds, r.dx));
		uint16_t h;
		bool ok;
		if (emmOpenDevice(nm, &h)) { r.ax = h; setCF(false); _openHandles.insert(h); ok = true; }
		else if (openFile(nm, r.ax, &h)) { r.ax = h; setCF(false); _openHandles.insert(h); ok = true; }
		else { r.ax = _errlevel; setCF(true); ok = false; }
		if (getenv("STJR_TRACE_FILES"))
			fprintf(stderr, "[open] %s -> %s (err=%d)\n", nm.c_str(), ok ? "OK" : "FAIL", ok ? 0 : r.ax);
		return true;
	}
	case 0x3E:	// Close file
		if (closeFile(r.bx)) setCF(false);
		else { r.ax = _errlevel; setCF(true); }
		return true;
	case 0x3F: {	// Read
		uint16_t n = r.cx;
		bool ok = readFile(r.bx, segOff(_cpu->r.ds, r.dx), &n);
		if (ok) { r.ax = n; setCF(false); }
		else { r.ax = _errlevel; setCF(true); }
		if (getenv("STJR_TRACE_FILES"))
			fprintf(stderr, "[read] h=%d n=%d -> %s (got %d, err=%d)\n", r.bx, r.cx, ok ? "OK" : "FAIL", ok ? r.ax : 0, ok ? 0 : r.ax);
		return true;
	}
	case 0x40: {	// Write
		uint16_t n = r.cx;
		if (writeFile(r.bx, segOff(_cpu->r.ds, r.dx), &n)) { r.ax = n; setCF(false); }
		else { r.ax = _errlevel; setCF(true); }
		return true;
	}
	case 0x42: {	// Seek -- DOSBox: Bit32u pos = (reg_cx<<16) + reg_dx
		int32_t pos = (int32_t)((((uint32_t)r.cx << 16) | (uint32_t)r.dx));
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[seek] h=%d pos=%d kind=%d\n", r.bx, pos, cpu.al());
		uint32_t np = 0;
		if (seekFile(r.bx, &pos, cpu.al(), &np)) {
			r.ax = (uint16_t)(np & 0xFFFF); r.dx = (uint16_t)(np >> 16); setCF(false);
		} else {
			r.ax = _errlevel; setCF(true);
			// STJR86_STALL=1: a failed seek that the guest retries is the signature of the
			// post-intro spin (AX=6 invalid handle, BX=24, AL=2, forever).  Dump enough
			// guest state once to see where the bogus handle came from.
			_seekFailDiag++;
			if (getenv("STJR86_STALL") && _seekFailDiag <= 3) {
				fprintf(stderr, "[seekfail] #%d err=%u h=%u pos=%d kind=%u | AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X DS=%04X ES=%04X SS=%04X SP=%04X CS=%04X IP=%04X\n",
				        (int)_seekFailDiag, _errlevel, r.bx, pos, cpu.al(),
				        r.ax, r.bx, r.cx, r.dx, r.si, r.di, r.bp, r.ds, r.es, r.ss, r.sp,
				        cpu.r.cs, (uint16_t)cpu.ip);
				fprintf(stderr, "[seekfail]   handles 0..31:");
				for (int i = 0; i < 32; i++) fprintf(stderr, " %d", _handle[i]);
				fprintf(stderr, "\n");
				uint32_t ss = segOff(r.ss, r.sp);
				fprintf(stderr, "[seekfail]   stack:");
				for (int i = 0; i < 16; i++)
					fprintf(stderr, " [%04X]=%04X", (uint16_t)(r.sp + i * 2), rd16(ss + i * 2));
				fprintf(stderr, "\n");
				if (r.bp) {
					uint32_t bp = segOff(r.ss, r.bp);
					fprintf(stderr, "[seekfail]   locals:");
					for (int i = -4; i <= 8; i++)
						fprintf(stderr, " %s%04X=%04X", i < 0 ? "-" : "+",
						        (uint16_t)(i < 0 ? -i : i) * 2, rd16(bp + (int)(i * 2)));
					fprintf(stderr, "\n");
				}
				uint32_t ds = segOff(r.ds, r.si);
				fprintf(stderr, "[seekfail]   DS:SI:");
				for (int i = 0; i < 8; i++) fprintf(stderr, " +%02X=%04X", i * 2, rd16(ds + i * 2));
				fprintf(stderr, "\n");
				uint32_t dd = segOff(r.ds, r.di);
				fprintf(stderr, "[seekfail]   DS:DI:");
				for (int i = 0; i < 8; i++) fprintf(stderr, " +%02X=%04X", i * 2, rd16(dd + i * 2));
				fprintf(stderr, "\n");
				// The instruction pipe shows the guest walking through a region filled with
				// 0x15 bytes (05 15 15 = add ax,1515), so dump the code area and the filler.
				{
					const uint32_t csla = segOff(cpu.r.cs, (uint16_t)cpu.ip);
					fprintf(stderr, "[seekfail]   bytes at CS:IP-0x40:");
					for (int i = -0x40; i < 0x20; i += 2) fprintf(stderr, " %02X%02X", cpu.readMem8(csla + i), cpu.readMem8(csla + i + 1));
					fprintf(stderr, "\n");
					// STJR86_WWATCH post-mortem: final content of the window plus the last
					// writes into it (newest last) — shows who clobbered an area the guest
					// later executes or reads.
					if (g_watchWrtAddr != 0xFFFFFFFFu) {
						fprintf(stderr, "[seekfail]   window %05X..%05X content:", g_watchWrtAddr, g_watchWrtAddr + 31);
						for (int i = 0; i < 32; i += 2) fprintf(stderr, " %02X%02X", cpu.readMem8(g_watchWrtAddr + i), cpu.readMem8(g_watchWrtAddr + i + 1));
						fprintf(stderr, "\n");
						const uint32_t tot = g_watchWrtRingN < WWATCH_RING ? g_watchWrtRingN : WWATCH_RING;
						fprintf(stderr, "[seekfail]   last %u of %u writes into the window:\n", tot, g_watchWrtHits);
						for (uint32_t k = 0; k < tot; k++) {
							const uint32_t i = (g_watchWrtRingN + k) % WWATCH_RING;
							const WWatchHit &h = g_watchWrtRing[i];
							fprintf(stderr, "[seekfail]     wwatch#%u: write%d %05X = %08X from %04X:%04X [%02X %02X %02X %02X %02X %02X] AX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X DS=%04X ES=%04X SP=%04X\n",
									h.n, h.size, h.addr, h.v, h.cs, h.ip, h.op[0], h.op[1], h.op[2], h.op[3], h.op[4], h.op[5],
									h.ax, h.cx, h.dx, h.si, h.di, h.bp, h.ds, h.es, h.sp);
						}
						fflush(stderr);
					}
					// Byte histogram of the 64K segment: is it code or filler?
					int hist[256];
					for (int i = 0; i < 256; i++) hist[i] = 0;
					const uint32_t sa = segOff(0x1D3A, 0);
					for (uint32_t i = 0; i < 0x10000; i++) hist[cpu.readMem8(sa + i)]++;
					fprintf(stderr, "[seekfail]   seg 1D3A byte histogram (top): ");
					for (int k = 0; k < 6; k++) {
						int best = -1, bv = -1;
						for (int i = 0; i < 256; i++) if (hist[i] > bv) { bv = hist[i]; best = i; }
						fprintf(stderr, "%02X:%d ", best, bv);
						hist[best] = 0;
					}
					fprintf(stderr, "\n");
				}
				// Which files does the game have open right now?
				for (int i = 3; i < 32; i++) {
					if (!_sft[i].used) continue;
					int hh = -1;
					for (int j = 0; j < 32; j++) if (_handle[j] == i) { hh = j; break; }
					fprintf(stderr, "[seekfail]   sft slot %d handle %d iso=%d size=%u off=%u name=%s\n",
					        i, hh, (int)_sft[i].iso, _sft[i].size, _sft[i].offset, _sft[i].name.c_str());
				}
			}
		}
		return true;
	}
	case 0x0E:	// Select default drive.  DOSBox: DOS_SetDefaultDrive(DL); AL = DOS_DRIVES.
		if (r.dx < 26 && (r.dx < 2 || r.dx == 2 || r.dx == 3)) _curDrive = (uint8_t)r.dx;
		r.ax = 26;
		setCF(false);
		return true;
	case 0x19:	// Get current default drive
		r.ax = _curDrive;
		return true;
	case 0x4E:	// Find first matching file (CX = attribute mask, DS:DX = pattern)
		if (findFirst(cpu, false)) { r.ax = 0; setCF(false); }
		else { r.ax = _errlevel; setCF(true); }
		return true;
	case 0x4F:	// Find next matching file
		if (findFirst(cpu, true)) { r.ax = 0; setCF(false); }
		else { r.ax = _errlevel; setCF(true); }
		return true;
	case 0x43: {	// Get/set file attributes
		std::string nm = guestStr(segOff(_cpu->r.ds, r.dx));
		if (cpu.al() == 0) {
			uint16_t a = r.cx;
			if (getFileAttr(nm, &a)) { r.cx = a; r.ax = a; setCF(false); }
			else { r.ax = _errlevel; setCF(true); }
		} else if (cpu.al() == 1) { r.ax = 0x202; setCF(false); }
		else { r.ax = 1; setCF(true); }
		return true;
	}
	case 0x44: {	// IOCTL: Get Device Information (AL=00)
		if (cpu.al() == 0) {
			int s = handleOf(r.bx);
			if (s < 0 || !_sft[s].used) { r.ax = ERR_INVALID_HANDLE; setCF(true); return true; }
			uint16_t info = _sft[s].info;
			if (info & 0x8000) r.dx = info;
			else {
				uint8_t hd = _sft[s].drive;
				if (hd == 0xFF) hd = 2;                 // DOSBox defaults to C:
				r.dx = (uint16_t)((info & 0xFFE0) | hd);
			}
			r.ax = r.dx;
			setCF(false);
			return true;
		}
		snprintf(_lastUnknown, sizeof _lastUnknown, "INT21 44 AL=%02X", cpu.al());
		r.ax = ERR_FUNCTION_INVALID; setCF(true);
		return true;
	}
	case 0x2A: {	// Get system date
		int y = _dateYear, m = _dateMonth, d = _dateDay;
		int a = (14 - m) / 12, yy = y - a, mm = m + 12 * a - 2;
		cpu.setAl((uint8_t)((d + yy + (yy / 4) - (yy / 100) + (yy / 400) + (31 * mm) / 12) % 7));
		r.cx = (uint16_t)y; cpu.setDh((uint8_t)m); cpu.setDl((uint8_t)d);
		return true;
	}
	case 0x2C:	// Get system time
		cpu.setCh((uint8_t)_timeH); cpu.setCl((uint8_t)_timeM);
		cpu.setDh((uint8_t)_timeS); cpu.setDl((uint8_t)_timeHundredths);
		return true;
	case 0x2E: cpu.setAl(_verify); return true;
	case 0x34: r.bx = 0; cpu.setAh(0); cpu.setAl(_indos); return true;   // Get INDOS flag
	case 0x51: r.bx = _psp; return true;                                 // Get PSP address
	case 0x62: r.bx = _psp; return true;                                 // Get PSP address (ext)
	case 0x59: r.ax = _errlevel; r.bx = 0; r.cx = 0; r.dx = 0; return true;
	case 0x4D: cpu.setAl(_errlevel); setCF(_errlevel != 0); return true;
	case 0x4C:
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[INT 21h AH=4C] at CS:IP=%04X:%04X al=%02X\n", _cpu->r.cs, (uint16_t)_cpu->ip, cpu.al());
		_exitCode = cpu.al(); _terminated = true; cpu.halted = true; return true;    // Terminate
	case 0x20:
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[INT 21h AH=20] at CS:IP=%04X:%04X\n", _cpu->r.cs, (uint16_t)_cpu->ip);
		_exitCode = 0; _terminated = true; cpu.halted = true; return true;
	default:
		snprintf(_lastUnknown, sizeof _lastUnknown, "INT21 AH=%02X", ah);
		return false;           // not modelled -> the driver re-syncs from the oracle
	}
}

// Which platform calls this kernel actually computes (everything else is served by
// re-playing the oracle's post-service CPU state).
// The DOSBox F000 BIOS timer handler (INT 08h) is reached through the callback
// trampoline; its own instructions live above the traced CS window, so the core never
// sees them.  What it leaves behind in guest RAM is captured in the write log: every
// tick writes an incremented dword at 0x0046C (BIOS tick counter, 18.2 Hz) and a zero
// byte at 0x0043F, pushes AX/DX/DS around an INT 1Ch that stays inside the ROM, and
// IRETs without touching the interrupted task's registers.
void Stjr86Kernel::romTimerTick() {
	uint32_t t = rd32(0x46C) + 1;
	// The documented IBM midnight rollover (24 h of 18.2 Hz ticks); far outside every
	// window captured so far, kept for completeness.
	if (t >= 1573040u) { t = 0; wr8(0x470, 1); }
	wr32(0x46C, t);
	wr8(0x43F, 0);
}

// ---------------------------------------------------------------- mouse INT 33h
// Guest-visible semantics of DOSBox src/ints/mouse.cpp INT33_Handler().  Cursor
// *drawing* (DrawCursor / RestoreCursorBackground, which touch the framebuffer and
// the BIOS character cells) belongs to the video model (P3); everything else in that
// handler is register state, which is what this reproduces.  Host mouse motion is
// absent in a headless capture, so mickey counters only ever change through AH=04/07/08.

void Stjr86Kernel::mouseNewVideoMode() {                  // Mouse_NewVideoMode()
	uint8_t mode = rd8(0x449);                            // BIOS_VIDEO_MODE
	switch (mode) {
	case 0x00: case 0x01: case 0x02: case 0x03: {
		uint8_t rows = rd8(0x40u * 16u + 0x84u);          // BIOSMEM_NB_ROWS
		if (rows == 0 || rows > 250) rows = 25 - 1;
		_mMaxY = (int16_t)(8 * (rows + 1) - 1);
		break;
	}
	case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a:
	case 0x0d: case 0x0e: case 0x13: _mMaxY = 199; break;
	case 0x0f: case 0x10: _mMaxY = 349; break;
	case 0x11: case 0x12: _mMaxY = 479; break;
	default: return;                                      // DOSBox: unhandled mode, keep old state
	}
	_mMode = mode;
	_mHidden = 1;
	_mMaxX = 639; _mMinX = 0; _mMinY = 0;
	_mGranMask = (mode == 0x0d || mode == 0x13) ? (int16_t)0xfffe : (int16_t)0xffff;
	_mMickeyX = 0; _mMickeyY = 0;                         // mouse.events = 0, PIC_RemoveEvents
	_mHotX = 0; _mHotY = 0;
	_mLanguage = 0; _mPage = 0;
	_mDoubleSpeed = 64;
	_mUpdX0 = 1; _mUpdY0 = 1; _mUpdX1 = 1; _mUpdY1 = 1;
	_mCursorType = 0;
	_mEnabled = true;
	_mOldHidden = 1;
}

void Stjr86Kernel::mouseReset() {                         // Mouse_Reset()
	_mHidden = 1;
	mouseNewVideoMode();
	_mMickeyPPX = 0; _mMickeyPPY = 0;                     // Mouse_SetMickeyPixelRate(8,16); no host motion
	_mMickeyX = 0; _mMickeyY = 0;
	_mX = (float)((_mMaxX + 1) / 2);
	_mY = (float)((_mMaxY + 1) / 2);
	_mSubMask = 0;
}

void Stjr86Kernel::mouseSetSensitivity(uint16_t px, uint16_t py, uint16_t dspeed) {
	if (px > 100) px = 100;
	if (py > 100) py = 100;
	if (dspeed > 100) dspeed = 100;
	_mSenvXVal = px; _mSenvYVal = py; _mDSpeedVal = dspeed;
	// DOSBox Mouse_SetSensitivity: senv = ((p-1)^2)/3600 + 1/3  (when both > 0).
	if (px && py) {
		float pxf = (float)(px - 1), pyf = (float)(py - 1);
		_mSenvX = (pxf * pxf) / 3600.0f + 1.0f / 3.0f;
		_mSenvY = (pyf * pyf) / 3600.0f + 1.0f / 3.0f;
	}
}

// Host-side motion: mirrors DOSBox Mouse_CursorMoved() with emulate=true (the
// host cursor moved).  Adds pixel motion scaled by pixelPerMickey and (when
// large) by senv, clamps to the [min,max] range.  Accumulates mickey counts
// for INT 33h AX=0B (read motion data).
void Stjr86Kernel::hostMouseMotion(float xrel, float yrel) {
	float dx = xrel * _mPixPerMickeyX;
	float dy = yrel * _mPixPerMickeyY;
	if (xrel > 1.0f || xrel < -1.0f || _mSenvX < 1.0f) dx *= _mSenvX;
	if (yrel > 1.0f || yrel < -1.0f || _mSenvY < 1.0f) dy *= _mSenvY;
	_mMickeyX += dx;
	_mMickeyY += dy;
	_mX += dx;
	_mY += dy;
	if (_mX > (float)_mMaxX) _mX = (float)_mMaxX;
	if (_mX < (float)_mMinX) _mX = (float)_mMinX;
	if (_mY > (float)_mMaxY) _mY = (float)_mMaxY;
	if (_mY < (float)_mMinY) _mY = (float)_mMinY;
}

// Absolute pointer placement (guest pixel units).  Accumulate the mickey delta so
// motion readers (AX=0B) still observe the move, then set the absolute position the
// position reader (AX=03) returns.  Clamped to the guest's AX=07/08 range.
void Stjr86Kernel::hostMouseScreen(float sx, float sy, int sw, int sh) {
	if (sw <= 0) sw = 1;
	if (sh <= 0) sh = 1;
	float gx = (float)_mMinX + (sx / (float)sw) * ((float)_mMaxX - (float)_mMinX + 1.0f);
	float gy = (float)_mMinY + (sy / (float)sh) * ((float)_mMaxY - (float)_mMinY + 1.0f);
	hostMouseAbsolute(gx, gy);
}

void Stjr86Kernel::hostMouseAbsolute(float x, float y) {
	if (x < (float)_mMinX) x = (float)_mMinX;
	if (x > (float)_mMaxX) x = (float)_mMaxX;
	if (y < (float)_mMinY) y = (float)_mMinY;
	if (y > (float)_mMaxY) y = (float)_mMaxY;
	_mMickeyX += (x - _mX);
	_mMickeyY += (y - _mY);
	_mX = x;
	_mY = y;
}

// Host-side button: mirrors Mouse_ButtonPressed()/Mouse_ButtonReleased().  STJR
// polls AX=03 (return buttons in BX) and AX=05/06 (per-button press/release
// counts).  No IRQ12 needed since STJR does not install an INT 33h callback.
void Stjr86Kernel::hostMouseButton(int button, bool down) {
	if (button < 0 || button > 2) return;
	uint16_t posx = (uint16_t)((int16_t)(int32_t)_mX & _mGranMask);
	uint16_t posy = (uint16_t)(int16_t)_mY;
	if (down) {
		_mButtons |= (uint16_t)(1 << button);
		_mTimesP[button]++;
		_mLastPX[button] = posx;
		_mLastPY[button] = posy;
	} else {
		_mButtons &= (uint16_t)~(1 << button);
		_mTimesR[button]++;
		_mLastPX[button] = posx;
		_mLastPY[button] = posy;
	}
}

bool Stjr86Kernel::int33(Stjr86Cpu &cpu) {
	Reg16 &r = cpu.r;
	int16_t posX = (int16_t)(int32_t)_mX & _mGranMask;    // POS_X
	int16_t posY = (int16_t)(int32_t)_mY;                 // POS_Y
	switch (r.ax) {
	case 0x00: case 0x21:	// Reset driver (incl. hardware mask) / software reset
		mouseReset();
		r.ax = 0xffff; r.bx = 3;                          // MOUSE_BUTTONS
		return true;
	case 0x01:	// Show cursor
		if (_mHidden) _mHidden--;
		return true;
	case 0x02:	// Hide cursor
		_mHidden++;
		return true;
	case 0x03:	// Return position and button status  (the hottest call in the game)
		r.bx = _mButtons; r.cx = (uint16_t)posX; r.dx = (uint16_t)posY;
		return true;
	case 0x04:	// Position cursor
		if ((int16_t)r.cx >= _mMaxX) _mX = (float)_mMaxX;
		else if (_mMinX >= (int16_t)r.cx) _mX = (float)_mMinX;
		else if ((int16_t)r.cx != posX) _mX = (float)(int16_t)r.cx;
		if ((int16_t)r.dx >= _mMaxY) _mY = (float)_mMaxY;
		else if (_mMinY >= (int16_t)r.dx) _mY = (float)_mMinY;
		else if ((int16_t)r.dx != posY) _mY = (float)(int16_t)r.dx;
		return true;
	case 0x05: {	// Return button press data
		uint16_t but = r.bx;
		r.ax = _mButtons;
		if (but >= 3) but = 2;
		r.cx = _mLastPX[but]; r.dx = _mLastPY[but]; r.bx = _mTimesP[but];
		_mTimesP[but] = 0;
		return true;
	}
	case 0x06: {	// Return button release data
		uint16_t but = r.bx;
		r.ax = _mButtons;
		if (but >= 3) but = 2;
		r.cx = _mLastPX[but]; r.dx = _mLastPY[but]; r.bx = _mTimesR[but];
		_mTimesR[but] = 0;
		return true;
	}
	case 0x07: {	// Define horizontal cursor range
		int16_t mn, mx;
		if ((int16_t)r.cx < (int16_t)r.dx) { mn = (int16_t)r.cx; mx = (int16_t)r.dx; }
		else { mn = (int16_t)r.dx; mx = (int16_t)r.cx; }
		_mMinX = mn; _mMaxX = mx;
		if (_mX > (float)_mMaxX) _mX = (float)_mMaxX;
		if (_mX < (float)_mMinX) _mX = (float)_mMinX;
		return true;
	}
	case 0x08: {	// Define vertical cursor range
		int16_t mn, mx;
		if ((int16_t)r.cx < (int16_t)r.dx) { mn = (int16_t)r.cx; mx = (int16_t)r.dx; }
		else { mn = (int16_t)r.dx; mx = (int16_t)r.cx; }
		_mMinY = mn; _mMaxY = mx;
		if (_mY > (float)_mMaxY) _mY = (float)_mMaxY;
		if (_mY < (float)_mMinY) _mY = (float)_mMinY;
		return true;
	}
	case 0x09:	// Define graphics cursor (masks live in guest RAM; drawing is P3)
		_mHotX = (int16_t)r.bx; _mHotY = (int16_t)r.cx; _mCursorType = 2;
		return true;
	case 0x0a:	// Define text cursor
		_mCursorType = r.bx; _mTextAnd = r.cx; _mTextXor = r.dx;
		return true;
	case 0x0b:	// Read motion data
		r.cx = (uint16_t)(int16_t)(_mMickeyX * _mMickeyPPX);
		r.dx = (uint16_t)(int16_t)(_mMickeyY * _mMickeyPPY);
		_mMickeyX = 0; _mMickeyY = 0;
		return true;
	case 0x0c:	// Define interrupt subroutine parameters
		_mSubMask = r.cx; _mSubSeg = r.es; _mSubOfs = r.dx;
		return true;
	case 0x0f:	// Define mickey/pixel rate
		_mMickeyPPX = (float)(int16_t)r.cx; _mMickeyPPY = (float)(int16_t)r.dx;
		// DOSBox Mouse_SetMickeyPixelRate(px, py): pixelPerMickey = X_MICKEY/px.
		// Used only by hostMouseMotion (M4); existing tests don't read this.
		if (r.cx && r.dx) {
			_mPixPerMickeyX = 8.0f / (float)(int16_t)r.cx;
			_mPixPerMickeyY = 8.0f / (float)(int16_t)r.dx;
		}
		return true;
	case 0x10:	// Define screen region for updating
		_mUpdX0 = r.cx; _mUpdY0 = r.dx; _mUpdX1 = r.si; _mUpdY1 = r.di;
		return true;
	case 0x11:	// Get number of buttons
		r.ax = 0xffff; r.bx = 3;
		return true;
	case 0x13:	// Set double-speed threshold
		_mDoubleSpeed = r.bx ? r.bx : 64;
		return true;
	case 0x14: {	// Exchange event-handler
		uint16_t oldSeg = _mSubSeg, oldOfs = _mSubOfs, oldMask = _mSubMask;
		_mSubMask = r.cx; _mSubSeg = r.es; _mSubOfs = r.dx;
		r.cx = oldMask; r.dx = oldOfs; r.es = oldSeg;
		return true;
	}
	case 0x1a:	// Set mouse sensitivity
		mouseSetSensitivity(r.bx, r.cx, r.dx);
		return true;
	case 0x1b:	// Get mouse sensitivity
		r.bx = _mSenvXVal; r.cx = _mSenvYVal; r.dx = _mDSpeedVal;
		return true;
	case 0x1c:	// Set interrupt rate (host determined: nothing guest-visible)
		return true;
	case 0x1d:	// Set display page number
		_mPage = (uint8_t)(r.bx & 0xFF);
		return true;
	case 0x1e:	// Get display page number
		r.bx = _mPage;
		return true;
	case 0x1f:	// Disable mouse driver
		r.bx = 0; r.es = 0;
		_mEnabled = false; _mOldHidden = _mHidden; _mHidden = 1;
		return true;
	case 0x20:	// Enable mouse driver
		_mEnabled = true; _mHidden = _mOldHidden;
		return true;
	case 0x22:	// Set language for messages
		_mLanguage = r.bx;
		return true;
	case 0x23:	// Get language for messages
		r.bx = _mLanguage;
		return true;
	case 0x24:	// Get software version and mouse type
		r.bx = 0x805; cpu.setCh(0x04); cpu.setCl(0);
		return true;
	case 0x26:	// Get maximum virtual coordinates
		r.bx = _mEnabled ? 0x0000 : 0xffff;
		r.cx = (uint16_t)_mMaxX; r.dx = (uint16_t)_mMaxY;
		return true;
	case 0x31:	// Get current minimum/maximum virtual coordinates
		r.ax = (uint16_t)_mMinX; r.bx = (uint16_t)_mMinY;
		r.cx = (uint16_t)_mMaxX; r.dx = (uint16_t)_mMaxY;
		return true;
	default:	// 0x0d/0x0e/0x12/0x15/0x16/0x17/... -> driver resync
		return false;
	}
}

// ------------------------------------------------------------------ video INT 10h
// P3-lite: the guest-visible part of DOSBox's INT10_SetVideoMode() (src/ints/
// int10_modes.cpp).  A VGA mode set programs the emulated CRTC/sequencer/DAC (host
// side; the game's own port I/O is replayed from the capture) and then leaves a
// well-defined trail in the BIOS data area, the IVT and the video memory window -
// that trail is what the guest can read back, and it is reproduced here.
//
// Only VGA mode 0x13 (320x200x8, the mode STJR uses) is modelled; anything else
// asks for a driver resync.  The field values come from DOSBox's ModeList_VGA entry
// for 0x13 (twidth 0x28, plength 0x2000, theight 25 rows -> 0x18, cheight 8) and
// from FinishSetMode(); the sequence was verified against the captured write log of
// a real mode set (seq 4201619 of window r6):
//   00449=13 0044A=0028 0044C=2000 00463=03D4 00484=18 00485=0008 00487=60
//   00488=09 0048A=0B 004A8=C000:2E8F 00450..0045F=0 0044E=0 00462=0 0010C=C000:0100
void Stjr86Kernel::vgaSetMode13(bool clearmem) {
	wr8(0x449, 0x13);                                 // BIOSMEM_CURRENT_MODE
	wr16(0x44A, 0x0028);                              // BIOSMEM_NB_COLS    = twidth
	wr16(0x44C, 0x2000);                              // BIOSMEM_PAGE_SIZE  = plength
	wr16(0x463, 0x03D4);                              // BIOSMEM_CRTC_ADDRESS (unaligned word)
	wr8(0x484, 0x18);                                 // BIOSMEM_NB_ROWS    = theight-1
	wr16(0x485, 0x0008);                              // BIOSMEM_CHAR_HEIGHT = cheight
	wr8(0x487, (uint8_t)(0x60 | (clearmem ? 0x00 : 0x80)));  // BIOSMEM_VIDEO_CTL
	wr8(0x488, 0x09);                                 // BIOSMEM_SWITCHES
	wr8(0x48A, 0x0B);                                 // BIOSMEM_DCC_INDEX (VGA)
	// BIOSMEM_VS_POINTER (0x4A8): DOSBox writes int10.rom.video_save_pointers, the same
	// C000:xxxx pointer the video ROM already stored at boot, so it is left untouched.
	for (int i = 0; i < 16; i++) wr8(0x450 + i, 0);   // cursor position, pages 0..7
	wr16(0x44E, 0x0000);                              // BIOSMEM_CURRENT_START (page 0)
	wr8(0x462, 0x00);                                 // BIOSMEM_CURRENT_PAGE
	wr16(0x10C, 0x0100); wr16(0x10E, 0xC000);         // IVT 0x43 = int10.rom.font_8_first
	if (clearmem)
		for (uint32_t a = 0xA0000; a < 0xC0000; a++) wr8(a, 0);   // memset(vga.mem.linear,0,vmemsize)
	mouseNewVideoMode();                              // FinishSetMode() ends with this
}

// Generic BIOS-data-area trail for the standard VGA modes other than 0x13
// (which has its own golden-verified handler).  Field values follow DOSBox's
// ModeList_VGA + FinishSetMode(): the BIOSMEM_NB_ROWS/CHAR_HEIGHT fields always
// hold the *text* geometry (24 rows x 8), and only NB_COLS / PAGE_SIZE / CRTC
// address vary by mode.  Exactness is not golden-captured for these modes (STJR
// only ever selects 0x13 in observed runs); the goal is that a stray mode set
// leaves a coherent, non-crashing trail rather than an unhandled INT 10h.
void Stjr86Kernel::vgaSetModeGeneric(uint16_t mode, bool clearmem) {
	uint16_t nbCols = 40, pageSize = 0x2000;
	uint16_t crtc = 0x03D4;
	if (mode <= 0x07) {                 // text modes
		pageSize = 0x0800;
		nbCols = (mode == 0x02 || mode == 0x03 || mode == 0x07) ? 80 : (mode == 0x04 ? 32 : 40);
		if (mode == 0x06 || mode == 0x07) crtc = 0x03B4;   // mono CRTC
	} else if (mode >= 0x10 && mode <= 0x12) {
		pageSize = 0x4000;
	} else if (mode >= 0x08 && mode <= 0x0f) {
		pageSize = 0x2000;
	}
	wr8(0x449, (uint8_t)mode);                             // BIOSMEM_CURRENT_MODE
	wr16(0x44A, nbCols);                                   // BIOSMEM_NB_COLS
	wr16(0x44C, pageSize);                                 // BIOSMEM_PAGE_SIZE
	wr16(0x463, crtc);                                     // BIOSMEM_CRTC_ADDRESS
	wr8(0x484, 0x18);                                      // BIOSMEM_NB_ROWS (text rows-1)
	wr16(0x485, 0x0008);                                   // BIOSMEM_CHAR_HEIGHT
	wr8(0x487, (uint8_t)(0x60 | (clearmem ? 0x00 : 0x80))); // BIOSMEM_VIDEO_CTL
	wr8(0x488, 0x09);                                      // BIOSMEM_SWITCHES
	wr8(0x48A, 0x0B);                                      // BIOSMEM_DCC_INDEX (VGA)
	for (int i = 0; i < 16; i++) wr8(0x450 + i, 0);        // cursor positions, pages 0..7
	wr16(0x44E, 0x0000);                                   // BIOSMEM_CURRENT_START
	wr8(0x462, 0x00);                                      // BIOSMEM_CURRENT_PAGE
	if (clearmem)
		for (uint32_t a = 0xA0000; a < 0xC0000; a++) wr8(a, 0);
	mouseNewVideoMode();
}

bool Stjr86Kernel::int10(Stjr86Cpu &cpu) {
	Reg16 &r = cpu.r;
	switch (cpu.ah()) {
	case 0x00: {	// Set video mode
		uint16_t mode = (uint8_t)(r.ax & 0xFF);
		bool clearmem = true;
		if (mode & 0x80) { clearmem = false; mode -= 0x80; }   // AL bit 7: keep memory
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[int10-mode] AL=%02X clearmem=%d\n", (int)mode, (int)clearmem);
		if (mode == 0x13) { vgaSetMode13(clearmem); return true; }
		if (mode <= 0x13) { vgaSetModeGeneric(mode, clearmem); return true; }
		return false;                                      // SVGA modes (>0x13) unsupported
	}
	case 0x01: case 0x02: return true;   // Set cursor shape/position: no-op
	case 0x03: r.ax = 0; r.bx = 0; return true;   // Get cursor position
	case 0x0f: {   // Get video mode: AL=current mode, BH=page, DX=columns-1
		uint8_t mode = rd8(0x449);   // BIOSMEM_CURRENT_MODE
		cpu.setAl(mode);
		cpu.setBh(0);
		uint16_t cols = rd16(0x44A); // BIOSMEM_NB_COLS (set by vgaSetMode*)
		r.dx = cols ? (uint16_t)(cols - 1) : 0x004F;
		return true;
	}
	case 0x10: {   // Palette functions -- sub-dispatch on AL
		switch (cpu.al()) {
		case 0x00: {   // SET SINGLE PALETTE REGISTER (CGA/EGA)
			uint8_t idx = (uint8_t)(r.bx & 0xFF);
			uint8_t val = (uint8_t)(r.bx >> 8);
			if (idx < 256) {
				vga().rgb[idx][0] = ((val >> 2) & 7) << 5;
				vga().rgb[idx][1] = ((val >> 1) & 7) << 5;
				vga().rgb[idx][2] = (val & 1) << 7;
			}
			return true;
		}
		case 0x07: {   // GET SINGLE PALETTE REGISTER
			uint8_t idx = (uint8_t)(r.bx & 0xFF);
			uint8_t v = (idx < 256)
			  ? (uint8_t)(((vga().rgb[idx][0] >> 5) << 2) | ((vga().rgb[idx][1] >> 5) << 1) | (vga().rgb[idx][2] >> 7))
			  : 0;
			cpu.setBh(v);
			return true;
		}
		case 0x10: {   // SET INDIVIDUAL DAC REGISTER: BL=idx, BH=R, DH=G, CL=B
			uint8_t idx = (uint8_t)(r.bx & 0xFF);
			if (idx < 256) {
				vga().rgb[idx][0] = (uint8_t)(r.bx >> 8);
				vga().rgb[idx][1] = (uint8_t)(r.dx >> 8);
				vga().rgb[idx][2] = (uint8_t)(r.cx & 0xFF);
			}
			return true;
		}
		case 0x12: {   // SET BLOCK OF DAC REGISTERS: BX=start, CX=count, ES:DX=data
			uint32_t src = cpu.segOff(r.es, r.dx);
			uint16_t idx = r.bx;
			for (uint16_t i = 0; i < r.cx && (idx + i) < 256; i++) {
				vga().rgb[idx + i][0] = cpu.readMem8(src + i*3 + 0);
				vga().rgb[idx + i][1] = cpu.readMem8(src + i*3 + 1);
				vga().rgb[idx + i][2] = cpu.readMem8(src + i*3 + 2);
			}
			return true;
		}
		case 0x15: {   // GET INDIVIDUAL DAC REGISTER
			uint8_t idx = (uint8_t)(r.bx & 0xFF);
			if (idx < 256) {
				cpu.setDh(vga().rgb[idx][0]);
				cpu.setCh(vga().rgb[idx][1]);
				cpu.setCl(vga().rgb[idx][2]);
			} else { r.dx = 0; r.cx = 0; }
			return true;
		}
		case 0x17: {   // GET BLOCK OF DAC REGISTER
			uint32_t dst = cpu.segOff(r.es, r.dx);
			uint16_t idx = r.bx;
			for (uint16_t i = 0; i < r.cx && (idx + i) < 256; i++) {
				cpu.writeMem8(dst + i*3 + 0, vga().rgb[idx + i][0]);
				cpu.writeMem8(dst + i*3 + 1, vga().rgb[idx + i][1]);
				cpu.writeMem8(dst + i*3 + 2, vga().rgb[idx + i][2]);
			}
			return true;
		}
		default: return false;   // unmodelled palette subfunction
		}
	}
	case 0x1A:
		if (cpu.al() == 0x00) return true;
		if (cpu.al() == 0x01) { r.bx = 0x0012; return true; }   // VGA with 256KB
		return false;
	case 0x11: return true;   // Character generator: no-op (mode 13h only)
	case 0x12:
		if (cpu.al() == 0x30) { r.bx = 0x0C03; r.cx = 0; r.dx = 0; return true; }   // Get INR (VGA)
		return true;
	default:
		return false;
	}
}

// INT 15h AH=4Fh: "keyboard status" - used by the ROM INT 09 trampoline to check
// whether the 8042 output buffer holds data.  DOSBox's INT 15h handler (and the
// ROM trampoline) return CF=1 when data is pending, CF=0 when not.  Our 8042 model
// drains the buffer on every read (collapsed KEYDELAY timer), so there is never
// pending data: always return CF=0.  This is what the ROM trampoline needs to see
// to call IRQ1_Handler (which we service via the BDA ring, not the 8042 buffer).
bool Stjr86Kernel::int15(Stjr86Cpu &cpu) {
	if (cpu.ah() == 0x4f) { cpu.setFlag(Stjr86Cpu::fCF, false); return true; }   // "no data pending"
	return false;   // other INT 15h functions: not modelled
}

// INT 16h (BIOS keyboard).  The DOSBox BIOS INT 16 handler is a 7-byte ROM stub
// (sti; cli; cmp al,0Fh; iret) - it does nothing for AH != 0Fh - so the real work
// lives in the C++ CALLBACK_Setup (bios_keyboard.cpp INT16_Handler), which is
// invisible to the instruction trace.  We reproduce INT16_Handler directly: AH=00/01
// read the BDA ring, AH=02 reads the shift flags, AH=03/05/10/11/12/55 likewise.
bool Stjr86Kernel::int16(Stjr86Cpu &cpu) {
	_kbd.int16(cpu, cpu.ah());
	return true;
}

bool Stjr86Kernel::modelled(int vec, uint8_t ah) {
	switch (vec) {
	case 0x67: return true;          // EMS; emsInterrupt() asks for a resync on unknown AH
	case 0x33: return true;          // mouse; int33() asks for a resync on unknown AX
	case 0x10: return true;            // INT 10h: AH=00 mode, AH=10 palette (DAC), AH=01-03 cursor, AH=0F/1A/11/12 stubs
	case 0x16: return true;          // INT 16h (BIOS keyboard: AH=00/01/02/03/05/10/11/12/55)
	case 0x15: return ah == 0x4f;     // INT 15h AH=4Fh (keyboard status, called by the ROM INT 09 trampoline)
	case 0x20: return true;
	case 0x21:
		switch (ah) {
		case 0x00: case 0x01: case 0x07: case 0x08:
		case 0x0E: case 0x19: case 0x1A: case 0x20: case 0x25: case 0x2A: case 0x2C: case 0x2E: case 0x2F:
		case 0x30: case 0x34: case 0x35: case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x40:
		case 0x42: case 0x43: case 0x44: case 0x48: case 0x49: case 0x4A: case 0x4C:
		case 0x4D: case 0x4E: case 0x4F: case 0x51: case 0x58: case 0x59: case 0x62:
			return true;
		default: return false;
		}
	default: return false;
	}
}

uint64_t Stjr86Kernel::vecCount(int vec, uint8_t ah) const {
	std::map<uint32_t, uint64_t>::const_iterator it = _vecHist.find((uint32_t)vec | ((uint32_t)ah << 8));
	return it == _vecHist.end() ? 0 : it->second;
}

// ------------------------------------------------------------------ dispatch
bool Stjr86Kernel::interrupt(int vec, Stjr86Cpu &cpu) {
	// Hardware interrupt vectors (IRQ0-7 = INT 08-0F, the redirected 70-77) are
	// delivered by the PIC to *real* handler code living in the ROM shadow (the DOSBox
	// BIOS) or to a handler the game installed in RAM.  DOSBox runs them as ordinary
	// guest instructions - the captured record stream contains every one of them - so
	// the core must execute them, not service them here.
	if ((vec >= 0x08 && vec <= 0x0F) || (vec >= 0x70 && vec <= 0x77)) {
		if (cpu.ivtSegment(vec) < 0xC000) return false;   // handler in RAM: execute it
		// The vector still points into the ROM: DOSBox reaches it through the F000
		// callback trampoline and runs a host-side handler, so the only guest-visible
		// effect is "push a frame, return from the callback" - the trampoline's own
		// instructions live above the traced CS window and never appear in the record
		// stream.  Completing the return keeps the stream in step; no resync needed
		// (verified over window r6: 3 such interrupts, zero register divergence).
		_irqCallbacks++;
		if (vec == 0x08) romTimerTick();
		else if (vec == 0x09) {
			// DOSBox CB_IRQ1 pseudocode: push ax; in al, 0x60; mov ah, 0x4f; stc; int 15;
			// jc skip; callback IRQ1_Handler; skip: cli; mov al, 0x20; out 0x20, al; pop ax; iret.
			// We collapse this: pop the scancode from the 8042 output buffer (port 0x60) and
			// run the BIOS keyboard translation (the BDA ring + flags updates in stjr86kbd.cpp).
			uint8_t sc = _kbd.readPort60();
			_kbd.irq1(sc);
		}
		dosExit(cpu);
		return true;
	}
	// Handlers the game installed itself (INT 0, 9, 23 are re-pointed into the
	// game's own segments) must execute from RAM: only ROM/callback targets
	// (>= 0xC000, i.e. DOSBox's F000 trampolines) are serviced here.
	if (cpu.ivtSegment(vec) < 0xC000) return false;
	_calls[vec]++;
	uint8_t ah = cpu.ah();
	_lastKey = (uint32_t)vec | ((uint32_t)ah << 8);
	_vecHist[_lastKey]++;
	if (vec == 0x20) {
		_exitCode = 0; _terminated = true; cpu.halted = true;
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[INT 20h] at CS:IP=%04X:%04X\n", cpu.r.cs, (uint16_t)cpu.ip);
		return true;
	}
	if (modelled(vec, ah)) {
		// Oracle diff: emit the same field layout as the patched-DOSBox trace
		// (`# SYS <seq> vec=NN at CS:IP IN AX BX CX DX SI DI BP SP DS ES SS FLAGS OUT ...`).
		const bool sysTrace = getenv("STJR86_SYSTRACE") != nullptr;
		uint16_t sin[12], eout[12];
		uint16_t sCs = cpu.r.cs, sIp = (uint16_t)cpu.ip;
		if (sysTrace) {
			sin[0] = cpu.r.ax; sin[1] = cpu.r.bx; sin[2] = cpu.r.cx; sin[3] = cpu.r.dx;
			sin[4] = cpu.r.si; sin[5] = cpu.r.di; sin[6] = cpu.r.bp; sin[7] = cpu.r.sp;
			sin[8] = cpu.r.ds; sin[9] = cpu.r.es; sin[10] = cpu.r.ss; sin[11] = cpu.flags;
		}
		bool h = (vec == 0x21) ? int21(cpu)
		     : (vec == 0x67) ? emsInterrupt(cpu)
		     : (vec == 0x33) ? int33(cpu)
		     : (vec == 0x10) ? int10(cpu)
		     : (vec == 0x16) ? int16(cpu)
		     : (vec == 0x15) ? int15(cpu) : false;
		dosExit(cpu);
		if (sysTrace) {
			eout[0] = cpu.r.ax; eout[1] = cpu.r.bx; eout[2] = cpu.r.cx; eout[3] = cpu.r.dx;
			eout[4] = cpu.r.si; eout[5] = cpu.r.di; eout[6] = cpu.r.bp; eout[7] = cpu.r.sp;
			eout[8] = cpu.r.ds; eout[9] = cpu.r.es; eout[10] = cpu.r.ss; eout[11] = cpu.flags;
			fprintf(stderr, "# SYS %llu vec=%02X at %04X:%04X IN %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X OUT %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X %04X%s\n",
			        (unsigned long long)cpu.traceSeq, vec, sCs, sIp,
			        sin[0], sin[1], sin[2], sin[3], sin[4], sin[5], sin[6], sin[7], sin[8], sin[9], sin[10], sin[11],
			        eout[0], eout[1], eout[2], eout[3], eout[4], eout[5], eout[6], eout[7], eout[8], eout[9], eout[10], eout[11],
			        h ? "" : " UNHANDLED");
		}
		if (!h) { _resync = true; _resyncs++; }   // e.g. an INT 21h AH we fall through on
		if (getenv("STJR_DEBUG"))
			fprintf(stderr, "[svc] @%llu INT %02X AH=%02X -> AX=%04X BX=%04X DX=%04X CF=%d %s\n",
			        (unsigned long long)cpu.traceSeq, vec, ah, cpu.r.ax, cpu.r.bx, cpu.r.dx,
			        (int)(cpu.flags & 1), h ? "" : "(UNHANDLED)");
		return true;
	}
	// Not modelled: DOSBox executes this as a C++ callback, so the guest-visible
	// instruction stream is just the INT and its return.  Complete the return and
	// let the driver pull the post-service state from the oracle.
	snprintf(_lastUnknown, sizeof _lastUnknown, "INT %02Xh AH=%02X", vec, ah);
	dosExit(cpu);
	_resync = true; _resyncs++;
	return true;
}

// ---- EMS (INT 67h / EMMXXXX0): ported from DOSBox src/ints/ems.cpp ----------
// Error codes are the LIM 4.0 values DOSBox uses.
enum {
	EMM_NO_ERROR = 0x00, EMM_INVALID_HANDLE = 0x83, EMM_OUT_OF_HANDLES = 0x85,
	EMM_OUT_OF_LOG = 0x88, EMM_ZERO_PAGES = 0x89, EMM_LOG_OUT_RANGE = 0x8a,
	EMM_ILL_PHYS = 0x8b, EMM_PAGE_MAP_SAVED = 0x8d, EMM_NO_SAVED_PAGE_MAP = 0x8e,
	EMM_INVALID_SUB = 0x8f, EMM_NOT_FOUND = 0xa0
};

// Map (or unmap, target == 0xFFFFFFFF) four consecutive 4K pages starting at
// 4K page `first4k` onto EMS backing store: DOSBox's PAGING_MapPage loop.
void Stjr86Kernel::emsMap4k(int first4k, uint32_t target) {
	for (int i = 0; i < 4; i++) {
		int idx = first4k + i - 0xA0;
		if (idx < 0 || idx >= 0x100) continue;
		_cpu->emsTarget[idx] = target;
		if (target != 0xFFFFFFFFu) target += 0x1000;
	}
}

int Stjr86Kernel::emmAllocRuns(uint16_t pages) {
	for (int i = 0; i + (int)pages <= EMM_MAX_PAGES; i++) {
		bool ok = true;
		for (int j = 0; j < (int)pages; j++) if (_emsInUse[i + j]) { ok = false; break; }
		if (!ok) continue;
		for (int j = 0; j < (int)pages; j++) _emsInUse[i + j] = true;
		_emsFreePages = (uint16_t)(_emsFreePages - pages);
		return i;
	}
	return -1;
}

void Stjr86Kernel::emmFreeRun(uint16_t base, uint16_t pages) {
	for (int j = 0; j < (int)pages && (int)base + j < EMM_MAX_PAGES; j++)
		if (_emsInUse[base + j]) { _emsInUse[base + j] = false; _emsFreePages++; }
}

uint8_t Stjr86Kernel::emmAllocate(uint16_t pages, uint16_t &dh, bool canZero) {
	if (!pages && !canZero) return EMM_ZERO_PAGES;
	if (_emsFreePages < pages) return EMM_OUT_OF_LOG;
	uint16_t h = 1;
	while (_emsH[h].pages != NULL_HANDLE) {
		if (++h >= EMM_MAX_HANDLES) return EMM_OUT_OF_HANDLES;
	}
	int base = emmAllocRuns(pages);
	if (base < 0) return EMM_OUT_OF_LOG;
	_emsH[h].pages = pages;
	_emsH[h].base  = (uint16_t)base;
	dh = h;						// the handle only changes if there is no error (DOSBox)
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmReallocate(uint16_t handle, uint16_t &pages) {
	if (!validHandle(handle)) return EMM_INVALID_HANDLE;
	uint16_t oldp = _emsH[handle].pages;
	int b;
	if (oldp != 0) {
		if (_emsFreePages + oldp < pages) return EMM_OUT_OF_LOG;
		emmFreeRun(_emsH[handle].base, oldp);
		b = emmAllocRuns(pages);
		if (b < 0) return EMM_OUT_OF_LOG;
	} else {
		b = emmAllocRuns(pages);
		if (b < 0) return EMM_OUT_OF_LOG;
	}
	_emsH[handle].base  = (uint16_t)b;
	_emsH[handle].pages = pages;
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmRelease(uint16_t handle) {
	if (!validHandle(handle)) return EMM_INVALID_HANDLE;
	if (_emsH[handle].pages != 0) emmFreeRun(_emsH[handle].base, _emsH[handle].pages);
	_emsH[handle].base = 0;
	if (handle == 0) _emsH[handle].pages = 0;	// the OS handle is never deallocated
	else _emsH[handle].pages = NULL_HANDLE;
	_emsH[handle].saved = false;
	memset(_emsH[handle].name, 0, 8);
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmMapPage(uint16_t phys, uint16_t handle, uint16_t log) {
	if (phys >= EMM_MAX_PHYS) return EMM_ILL_PHYS;
	if (log == NULL_PAGE) {			// unmapping does not need a valid handle
		_emsMap[phys].handle = NULL_HANDLE;
		_emsMap[phys].page   = NULL_PAGE;
		emsMap4k(0xE0 + (int)phys * 4, 0xFFFFFFFFu);
		return EMM_NO_ERROR;
	}
	if (!validHandle(handle)) return EMM_INVALID_HANDLE;
	if (log >= _emsH[handle].pages) return EMM_LOG_OUT_RANGE;
	_emsMap[phys].handle = handle;
	_emsMap[phys].page   = log;
	emsMap4k(0xE0 + (int)phys * 4, EMS_STORE_BASE + (uint32_t)(_emsH[handle].base + log) * 0x4000u);
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmMapSegment(uint16_t segment, uint16_t handle, uint16_t log) {
	if (!((segment >= 0xA000 && segment < 0xB000) || (segment >= 0xD000 && segment < 0xF000)))
		return EMM_ILL_PHYS;
	int tphys = ((int)segment - 0xE000) / (0x1000 / EMM_MAX_PHYS);
	if (log == NULL_PAGE) {
		if (tphys >= 0 && tphys < EMM_MAX_PHYS) {
			_emsMap[tphys].handle = NULL_HANDLE; _emsMap[tphys].page = NULL_PAGE;
		} else {
			_emsSegMap[segment >> 10].handle = NULL_HANDLE; _emsSegMap[segment >> 10].page = NULL_PAGE;
		}
		emsMap4k(segment >> 8, 0xFFFFFFFFu);
		return EMM_NO_ERROR;
	}
	if (!validHandle(handle)) return EMM_INVALID_HANDLE;
	if (log >= _emsH[handle].pages) return EMM_LOG_OUT_RANGE;
	if (tphys >= 0 && tphys < EMM_MAX_PHYS) {
		_emsMap[tphys].handle = handle; _emsMap[tphys].page = log;
	} else {
		_emsSegMap[segment >> 10].handle = handle; _emsSegMap[segment >> 10].page = log;
	}
	emsMap4k(segment >> 8, EMS_STORE_BASE + (uint32_t)(_emsH[handle].base + log) * 0x4000u);
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmSavePageMap(uint16_t handle) {
	if ((handle >= EMM_MAX_HANDLES || _emsH[handle].pages == NULL_HANDLE) && handle != 0)
		return EMM_INVALID_HANDLE;
	if (_emsH[handle].saved) return EMM_PAGE_MAP_SAVED;
	for (int i = 0; i < EMM_MAX_PHYS; i++) _emsH[handle].pm[i] = _emsMap[i];
	_emsH[handle].saved = true;
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmRestoreMappingTable() {
	for (int i = 0; i < 0x40; i++) {
		if (i >= (0xE000 >> 10) && i < (0xE000 >> 10) + EMM_MAX_PHYS) continue;   // skip the page frame
		uint32_t t = 0xFFFFFFFFu;
		if (_emsSegMap[i].page != NULL_PAGE && validHandle(_emsSegMap[i].handle))
			t = EMS_STORE_BASE + (uint32_t)(_emsH[_emsSegMap[i].handle].base + _emsSegMap[i].page) * 0x4000u;
		emsMap4k(i << 2, t);        // 4K page index = segment >> 8 = (i << 10) >> 8
	}
	for (int i = 0; i < EMM_MAX_PHYS; i++) {
		uint32_t t = 0xFFFFFFFFu;
		if (_emsMap[i].page != NULL_PAGE && validHandle(_emsMap[i].handle))
			t = EMS_STORE_BASE + (uint32_t)(_emsH[_emsMap[i].handle].base + _emsMap[i].page) * 0x4000u;
		emsMap4k(0xE0 + i * 4, t);
	}
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmRestorePageMap(uint16_t handle) {
	if ((handle >= EMM_MAX_HANDLES || _emsH[handle].pages == NULL_HANDLE) && handle != 0)
		return EMM_INVALID_HANDLE;
	if (!_emsH[handle].saved) return EMM_NO_SAVED_PAGE_MAP;
	_emsH[handle].saved = false;
	for (int i = 0; i < EMM_MAX_PHYS; i++) _emsMap[i] = _emsH[handle].pm[i];
	return emmRestoreMappingTable();
}

uint8_t Stjr86Kernel::emmPagesForAllHandles(uint32_t table, uint16_t &handles) {
	handles = 0;
	for (uint16_t i = 0; i < EMM_MAX_HANDLES; i++) {
		if (_emsH[i].pages != NULL_HANDLE) {
			handles++;
			wr16(table, i);
			wr16(table + 2, _emsH[i].pages);
			table += 4;
		}
	}
	return EMM_NO_ERROR;
}

uint8_t Stjr86Kernel::emmNameSearch() {
	switch (_cpu->al()) {
	case 0x00: {	// get all handle names: (handle, 8-byte name) records
		uint32_t p = segOff(_cpu->r.es, _cpu->r.di);
		uint8_t n = 0;
		for (uint16_t h = 0; h < EMM_MAX_HANDLES; h++) {
			if (_emsH[h].pages == NULL_HANDLE) continue;
			n++;
			wr16(p, h);
			for (int i = 0; i < 8; i++) wr8(p + 2 + i, (uint8_t)_emsH[h].name[i]);
			p += 10;
		}
		_cpu->setAl(n);
		return EMM_NO_ERROR;
	}
	case 0x01: {	// search for a handle name
		char nm[9] = {0};
		uint32_t p = segOff(_cpu->r.ds, _cpu->r.si);
		for (int i = 0; i < 8; i++) nm[i] = (char)rd8(p + i);
		for (uint16_t h = 0; h < EMM_MAX_HANDLES; h++) {
			if (_emsH[h].pages == NULL_HANDLE) continue;
			if (memcmp(nm, _emsH[h].name, 8) == 0) { _cpu->r.dx = h; return EMM_NO_ERROR; }
		}
		return EMM_NOT_FOUND;
	}
	case 0x02:
		_cpu->r.bx = EMM_MAX_HANDLES;
		return EMM_NO_ERROR;
	default:
		return EMM_INVALID_SUB;
	}
}

uint8_t Stjr86Kernel::emmGetSetName() {
	uint16_t h = _cpu->r.dx;
	if (h >= EMM_MAX_HANDLES || _emsH[h].pages == NULL_HANDLE) return EMM_INVALID_HANDLE;
	uint32_t p = segOff(_cpu->r.es, _cpu->r.di);
	if (_cpu->al() == 0) {
		for (int i = 0; i < 8; i++) wr8(p + i, (uint8_t)_emsH[h].name[i]);
		return EMM_NO_ERROR;
	}
	if (_cpu->al() == 1) {
		for (int i = 0; i < 8; i++) _emsH[h].name[i] = (char)rd8(p + i);
		return EMM_NO_ERROR;
	}
	return EMM_INVALID_SUB;
}

// The EMS device: DOSBox registers device_EMM ("EMMXXXX0"), and opening it is how
// an application discovers EMS.  GetInformation() is 0xc080; Read/Write/Seek/Close
// all fail, so nothing else about it is guest-visible.
bool Stjr86Kernel::emmOpenDevice(const std::string &name, uint16_t *handle) {
	std::string n = name;
	for (size_t i = 0; i < n.size(); i++) n[i] = (char)toupper((unsigned char)n[i]);
	size_t s = n.find_last_of("\\/:");
	if (s != std::string::npos) n = n.substr(s + 1);
	if (n != "EMMXXXX0") return false;
	int slot = -1, h = -1;
	for (int i = 3; i < 32; i++) if (!_sft[i].used) { slot = i; break; }
	for (int i = 5; i < 32; i++) if (_handle[i] < 0) { h = i; break; }
	if (slot < 0 || h < 0) { setErr(ERR_TOO_MANY_OPEN); return false; }
	_sft[slot] = StjrSft{};
	_sft[slot].used = true; _sft[slot].f = nullptr;
	_sft[slot].info = 0xc080; _sft[slot].drive = 0xFF; _sft[slot].name = name;
	_handle[h] = slot;
	*handle = (uint16_t)h;
	// DOS_PSP::SetFileHandle: DOSBox keeps the job file table inside the guest PSP.
	pspSetFileHandle((uint8_t)h, (uint8_t)slot);
	return true;
}

// Returns false (with _resync set) for EMS functions we have not ported yet; the
// dispatch still performs the IRET, and the driver re-syncs from the oracle.
bool Stjr86Kernel::emsInterrupt(Stjr86Cpu &cpu) {
	Reg16 &r = cpu.r;
	const bool emsTrace = getenv("STJR86_EMSTRACE") != nullptr;
	struct EmsTraceOut {
		Stjr86Cpu *c;
		bool on;
		uint16_t ax, bx, cx, dx;
		uint32_t esdi;
		~EmsTraceOut() {
			if (on)
				fprintf(stderr, "[ems] IN AX=%04X BX=%04X CX=%04X DX=%04X ES:DI=%06X | OUT AH=%02X AL=%02X BX=%04X CX=%04X DX=%04X\n",
				        ax, bx, cx, dx, esdi, c->ah(), c->al(), c->r.bx, c->r.cx, c->r.dx);
		}
	} eto{&cpu, emsTrace, r.ax, r.bx, r.cx, r.dx, segOff(r.es, r.di) & 0xFFFFFFu};
	switch (cpu.ah()) {
	case 0x40:		cpu.setAh((uint8_t)(EMM_NO_ERROR)); break;			// Get Status
	case 0x41:		r.bx = 0xE000; cpu.setAh((uint8_t)(EMM_NO_ERROR)); break;	// Get PageFrame Segment
	case 0x42:		// Get number of pages (DX=total, BX=free)
		r.dx = EMM_MAX_PAGES;
		r.bx = _emsFreePages > 0x7fff ? 0x7fff : _emsFreePages;
		cpu.setAh((uint8_t)(EMM_NO_ERROR));
		break;
	case 0x43:		cpu.setAh((uint8_t)(emmAllocate(r.bx, r.dx, false))); break;
	case 0x44:		cpu.setAh((uint8_t)(emmMapPage(cpu.al(), r.dx, r.bx))); break;
	case 0x45:		cpu.setAh((uint8_t)(emmRelease(r.dx))); break;
	case 0x46:		cpu.setAh((uint8_t)(EMM_NO_ERROR)); cpu.setAl((uint8_t)(0x40)); break;	// Get EMM Version (4.0)
	case 0x47:		cpu.setAh((uint8_t)(emmSavePageMap(r.dx))); break;
	case 0x48:		cpu.setAh((uint8_t)(emmRestorePageMap(r.dx))); break;
	case 0x4b: {
		uint16_t n = 0;
		for (int i = 0; i < EMM_MAX_HANDLES; i++) if (_emsH[i].pages != NULL_HANDLE) n++;
		r.bx = n; cpu.setAh((uint8_t)(EMM_NO_ERROR));
		break;
	}
	case 0x4c:
		if (!validHandle(r.dx)) { cpu.setAh((uint8_t)(EMM_INVALID_HANDLE)); break; }
		r.bx = _emsH[r.dx].pages; cpu.setAh((uint8_t)(EMM_NO_ERROR));
		break;
	case 0x4d:		cpu.setAh((uint8_t)(emmPagesForAllHandles(segOff(r.es, r.di), r.bx))); break;
	case 0x4e: {	// Save/Restore Page Map
		uint32_t p;
		switch (cpu.al()) {
		case 0x00:
			p = segOff(r.es, r.di);
			for (int i = 0; i < EMM_MAX_PHYS; i++) { wr16(p, _emsMap[i].handle); wr16(p + 2, _emsMap[i].page); p += 4; }
			cpu.setAh((uint8_t)(EMM_NO_ERROR));
			break;
		case 0x01:
			p = segOff(r.ds, r.si);
			for (int i = 0; i < EMM_MAX_PHYS; i++) { _emsMap[i].handle = rd16(p); _emsMap[i].page = rd16(p + 2); p += 4; }
			cpu.setAh((uint8_t)(emmRestoreMappingTable()));
			break;
		case 0x02:
			p = segOff(r.es, r.di);
			for (int i = 0; i < EMM_MAX_PHYS; i++) { wr16(p, _emsMap[i].handle); wr16(p + 2, _emsMap[i].page); p += 4; }
			p = segOff(r.ds, r.si);
			for (int i = 0; i < EMM_MAX_PHYS; i++) { _emsMap[i].handle = rd16(p); _emsMap[i].page = rd16(p + 2); p += 4; }
			cpu.setAh((uint8_t)(emmRestoreMappingTable()));
			break;
		case 0x03:
			cpu.setAl((uint8_t)(EMM_MAX_PHYS * 4));
			cpu.setAh((uint8_t)(EMM_NO_ERROR));
			break;
		default:
			cpu.setAh((uint8_t)(EMM_INVALID_SUB));
			break;
		}
		break;
	}
	case 0x50: {	// Map/Unmap multiple handle pages
		cpu.setAh((uint8_t)(EMM_NO_ERROR));
		if (cpu.al() == 0) {
			uint32_t p = segOff(r.ds, r.si);
			for (int i = 0; i < r.cx; i++) {
				uint16_t log = rd16(p), phys = rd16(p + 2); p += 4;
				cpu.setAh((uint8_t)(emmMapPage(phys, r.dx, log)));
				if (cpu.ah() != EMM_NO_ERROR) break;
			}
		} else if (cpu.al() == 1) {
			uint32_t p = segOff(r.ds, r.si);
			for (int i = 0; i < r.cx; i++) {
				uint16_t log = rd16(p), segm = rd16(p + 2); p += 4;
				cpu.setAh((uint8_t)(emmMapSegment(segm, r.dx, log)));
				if (cpu.ah() != EMM_NO_ERROR) break;
			}
		} else cpu.setAh((uint8_t)(EMM_INVALID_SUB));
		break;
	}
	case 0x51:		cpu.setAh((uint8_t)(emmReallocate(r.dx, r.bx))); break;
	case 0x53:		cpu.setAh((uint8_t)(emmGetSetName())); break;
	case 0x54:		cpu.setAh((uint8_t)(emmNameSearch())); break;
	case 0x58: {	// Get mappable physical page array
		if (cpu.al() == 0) {
			uint32_t p = segOff(r.es, r.di);
			for (uint16_t i = 0; i < EMM_MAX_PHYS; i++) {
				wr16(p, (uint16_t)(0xE000 + i * (0x1000 / EMM_MAX_PHYS)));
				wr16(p + 2, i);
				p += 4;
			}
		}
		r.cx = EMM_MAX_PHYS;
		cpu.setAh((uint8_t)(EMM_NO_ERROR));
		break;
	}
	case 0x5a:		// Allocate standard/raw pages (zero pages allowed here)
		if (cpu.al() <= 1) cpu.setAh((uint8_t)(emmAllocate(r.bx, r.dx, true)));
		else cpu.setAh((uint8_t)(EMM_INVALID_SUB));
		break;
	default:
		snprintf(_lastUnknown, sizeof _lastUnknown, "EMS AH=%02X AL=%02X", cpu.ah(), cpu.al());
		_resync = true;
		return false;
	}
	return true;
}

uint64_t Stjr86Kernel::callCount(int v) const { return _calls[v]; }
void Stjr86Kernel::pushKey(uint16_t sc) { _kbd.pushKey((uint8_t)sc); }

// ---------------------------------------------------------------------------
// P6: Sound Blaster 16 (base 0x220) + MPU-401 (0x330) register model.
// Every rule below is a line-for-line reading of DOSBox src/hardware/sblaster.cpp
// (read_sb/write_sb, CTMIXER_Read/Write, DSP_DoReset/DSP_DoWrite) and
// src/hardware/mpu401.cpp (MPU401_ReadStatus/ReadData) for the oracle's default
// configuration: sbtype=sb16, sbbase=220, sbirq=7, sbdma=1, sbdma16=5, mpu401=smart.
// Ports with no installed handler return 0xff and drop writes (iohandler.cpp
// IO_ReadDefault -> IO_ReadBlocked), which is what the game's "MPU-401" accesses at
// 0x228/0x229 hit: DOSBox installs the SB16 handlers for base+4..0xf *skipping* +8
// and +9, and MPU401 itself lives at 0x330/0x331.
// ---------------------------------------------------------------------------

// --- STJR86_AUDIO_TRACE ------------------------------------------------------
// STJR86_AUDIO_TRACE=/abs/path.txt logs a decoded, timestamped timeline of every
// guest access to audio-relevant I/O: 8237 DMA controller (+page regs), PIT,
// speaker PPI (0x61), PIC, SB16 (0x220-0x22f) and MPU-401 (0x330/0x331), plus
// pseudo-events from the SB DMA engine.  Used to diagnose silent-audio bugs from
// the real handshake: what the game polled, what we returned, where it gave up.
// MPU-401 reads are capped at 200 lines (a GM probe can poll >100k times); the
// whole trace caps at 50000 lines.
FILE *Stjr86Kernel::g_audioTrace = nullptr;
bool Stjr86Kernel::g_audioTraceTried = false;
int Stjr86Kernel::g_audioTraceLines = 0;
int Stjr86Kernel::g_mpuTraceReads = 0;

void Stjr86Kernel::audioTraceInit() {
	if (!g_audioTraceTried) {
		g_audioTraceTried = true;
		if (const char *p = getenv("STJR86_AUDIO_TRACE")) g_audioTrace = fopen(p, "wb");
	}
}

bool Stjr86Kernel::audioTraceable(uint16_t p) {
	if (p <= 0x0f) return true;                                     // 8237 ctrl 0
	if (p >= 0x81 && p <= 0x8f) return true;                        // DMA page regs / ctrl 1 status
	if (p >= 0xc0 && p <= 0xcf) return true;                        // 8237 ctrl 1 addr/count
	if (p == 0xd4 || p == 0xd6) return true;                        // ctrl 1 flip-flop/mask
	if (p == 0x61) return true;                                     // speaker gate (PPI)
	if (p >= 0x40 && p <= 0x43) return true;                        // PIT
	if (p == 0x20 || p == 0x21 || p == 0xa0 || p == 0xa1) return true;  // PIC (EOI/IMR)
	if (p >= 0x220 && p <= 0x22f) return true;                      // SB16
	if (p >= 0x330 && p <= 0x331) return true;                      // MPU-401
	return false;
}

const char *Stjr86Kernel::audioPortName(uint16_t p) {
	switch (p) {
	case 0x000: return "DMA_ADDR0";  case 0x001: return "DMA_CNT0";
	case 0x002: return "DMA_ADDR1";  case 0x003: return "DMA_CNT1";
	case 0x004: return "DMA_ADDR2";  case 0x005: return "DMA_CNT2";
	case 0x006: return "DMA_ADDR3";  case 0x007: return "DMA_CNT3";
	case 0x008: return "DMA_STATUS"; case 0x009: return "DMA_REQ";
	case 0x00A: return "DMA_MASK";   case 0x00B: return "DMA_MODE";
	case 0x00C: return "DMA_FFCLR";  case 0x00D: return "DMA_MSTRCLR";
	case 0x00E: return "DMA_PRESET"; case 0x00F: return "DMA_INTAB";
	case 0x081: return "DMA_PAGE2";  case 0x082: return "DMA_PAGE3"; case 0x083: return "DMA_PAGE1";
	case 0x088: return "DMA16_STAT"; case 0x089: return "DMA_PAGE6"; case 0x08A: return "DMA_PAGE7";
	case 0x08B: return "DMA_PAGE5";  case 0x087: return "DMA16_CLR";
	case 0x0C4: return "D16_ADDR5";  case 0x0C5: return "D16_CNT5";
	case 0x0C6: return "D16_ADDR6";  case 0x0C7: return "D16_CNT6";
	case 0x0C8: return "D16_ADDR7";  case 0x0C9: return "D16_CNT7";
	case 0x0D4: return "D16_FFCLR";  case 0x0D6: return "D16_MASK";
	case 0x061: return "PPI_SPKR";
	case 0x040: return "PIT_C0"; case 0x041: return "PIT_C1"; case 0x042: return "PIT_C2"; case 0x043: return "PIT_CTL";
	case 0x020: return "PIC_CMD"; case 0x021: return "PIC_IMR"; case 0x0A0: return "PIC2_CMD"; case 0x0A1: return "PIC2_IMR";
	case 0x220: return "SB_WR0?";
	case 0x222: return "SB_DSP_WR"; case 0x223: return "SB_DSP_WR";
	case 0x224: return "SB_MIX_IDX"; case 0x225: return "SB_MIX_DAT"; case 0x226: return "SB_DSP_RESET";
	case 0x22A: return "SB_DSP_DATA"; case 0x22C: return "SB_DSP_C/WST"; case 0x22D: return "SB_DSP_WR";
	case 0x22E: return "SB_DSP_RSTA"; case 0x22F: return "SB_DSP_ACK16";
	case 0x330: return "MPU_DATA"; case 0x331: return "MPU_CMD";
	default: return "?";
	}
}

void Stjr86Kernel::audioTraceLog(long tms, uint16_t port, uint8_t val, bool write) {
	if (!g_audioTrace || g_audioTraceLines >= 50000) return;
	if ((port == 0x330 || port == 0x331) && (!write || port == 0x330)) {
		if (g_mpuTraceReads >= 200) {
			if (g_mpuTraceReads == 200) {
				g_mpuTraceReads++;
				fprintf(g_audioTrace, "t=%7ld    MPU access trace suppressed after 200\n", tms);
			}
			return;
		}
		g_mpuTraceReads++;
	}
	fprintf(g_audioTrace, "t=%7ld %c %03X %-13s val=%02X\n", tms, write ? 'W' : 'R', port,
	        audioPortName(port), val);
	g_audioTraceLines++;
	if ((g_audioTraceLines & 255) == 0) fflush(g_audioTrace);
}

void Stjr86Kernel::audioTraceMsg(long tms, const char *fmt, ...) {
	if (!g_audioTrace || g_audioTraceLines >= 50000) return;
	fprintf(g_audioTrace, "t=%7ld *** ", tms);
	va_list ap; va_start(ap, fmt); vfprintf(g_audioTrace, fmt, ap); va_end(ap);
	fputc('\n', g_audioTrace);
	g_audioTraceLines++;
	fflush(g_audioTrace);
}

// --- MPU-401 stub when MIDI is disabled (STJR86_MPU unset) --------------------
// The kernel itself answers 0x330/0x331 here.  It used to return a *constant*
// 0xbf/0xfe, which BREAKS the game's MIDI probe: the probe writes 0xFF (reset)
// to 0x331 and then polls status until an ACK (0xFE) is pending on the data
// port.  The trace (STJR86_AUDIO_TRACE) shows exactly 2^17 status reads and a
// timeout - and immediately afterwards the game writes 0xD3 (speaker off),
// resets the DSP and never touches SB16 again: the whole audio stack went down
// with the MIDI probe (silent Interplay logo).  The glue MPU-401 in stjr86emu
// queues ACKs after every command (DOSBox mpu401.cpp semantics) and the probe
// passes there - so do the same here with no synth attached: every command
// queues ACK 0xFE; data-port MIDI is swallowed.  The game then believes MIDI is
// present (music inaudible) and proceeds to start its SB digital path.
// Status semantics match the glue: 0x3f = reply queued (data readable), 0xbf = idle.
static uint8_t s_mpuAckQ[16];
static int s_mpuAckHead = 0, s_mpuAckTail = 0;

static void mpuStubQueue(uint8_t b) {
	int next = (s_mpuAckTail + 1) & 15;
	if (next != s_mpuAckHead) { s_mpuAckQ[s_mpuAckTail] = b; s_mpuAckTail = next; }
}
static bool mpuStubEmpty() { return s_mpuAckHead == s_mpuAckTail; }
static uint8_t mpuStubRead() {
	if (s_mpuAckHead != s_mpuAckTail) {
		uint8_t b = s_mpuAckQ[s_mpuAckHead];
		s_mpuAckHead = (s_mpuAckHead + 1) & 15;
		return b;
	}
	return 0xfe;                       // MSG_MPU_ACK when nothing queued
}
static void mpuStubCommand(uint8_t v) {
	if (v == 0xff) s_mpuAckHead = s_mpuAckTail = 0;      // reset: clear queues
	switch (v) {
	case 0xac: mpuStubQueue(0xfe); mpuStubQueue(0x01); return;   // OEM revision
	case 0xad: mpuStubQueue(0xfe); mpuStubQueue(0x00); return;   // firmware revision
	case 0xaf: mpuStubQueue(0xfe); mpuStubQueue(100);  return;   // tempo
	case 0xfe: return;                                          // clear buffers: no ACK
	default:   mpuStubQueue(0xfe); return;                      // ACK everything else
	}
}

// DSP_cmd_len_sb16[] from sblaster.cpp (input bytes per command)
static const uint8_t sb16CmdLen[256] = {
  0,0,0,0, 1,2,0,0, 1,0,0,0, 0,0,2,1,  // 0x00
  1,0,0,0, 2,2,2,2, 0,0,0,0, 0,0,0,0,  // 0x10 ("Wari hack" variant DOSBox uses)
  0,0,0,0, 2,0,0,0, 0,0,0,0, 0,0,0,0,  // 0x20
  0,0,0,0, 0,0,0,0, 1,0,0,0, 0,0,0,0,  // 0x30
  1,2,2,0, 0,0,0,0, 2,0,0,0, 0,0,0,0,  // 0x40
  0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0x50
  0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0x60
  0,0,0,0, 2,2,2,2, 0,0,0,0, 0,0,0,0,  // 0x70
  2,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0x80
  0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0x90
  0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0xa0
  3,3,3,3, 3,3,3,3, 3,3,3,3, 3,3,3,3,  // 0xb0
  3,3,3,3, 3,3,3,3, 3,3,3,3, 3,3,3,3,  // 0xc0
  0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,  // 0xd0
  1,0,1,0, 1,0,0,0, 0,0,0,0, 0,0,0,0,  // 0xe0
  0,0,0,0, 0,0,0,0, 0,1,0,0, 0,0,0,0   // 0xf0
};

/* MAKEPROVOL(): SB16 keeps 5-bit register values, the port returns 8 bits */
static uint8_t sbMakeProVol(const uint8_t v[2]) {
	return (uint8_t)((((v[0] & 0x1e) << 3) | ((v[1] & 0x1e) >> 1)) & 0xff);
}
/* SETPROVOL(): the port value is 8-bit on SB16 (mask 1) */
static void sbSetProVol(uint8_t v[2], uint8_t val) {
	v[0] = (uint8_t)(((val & 0xf0) >> 3) | 1);
	v[1] = (uint8_t)(((val & 0x0f) << 1) | 1);
}

uint8_t Stjr86Kernel::sbCtmixerRead() {
	switch (_sb.mixerIndex) {
	case 0x00: return 0x00;                                  // RESET
	case 0x02: return (uint8_t)((_sb.master[1] >> 1) & 0xe);
	case 0x22: return sbMakeProVol(_sb.master);
	case 0x04: return sbMakeProVol(_sb.dac);
	case 0x06: return (uint8_t)((_sb.fm[1] >> 1) & 0xe);
	case 0x08: return (uint8_t)((_sb.cda[1] >> 1) & 0xe);
	case 0x0a: return (uint8_t)((_sb.mic >> 2) & 7);         // SB16: mic, masked 7
	case 0x0e: return (uint8_t)(0x11 | (_sb.stereo ? 0x02 : 0) | (_sb.filtered ? 0x20 : 0));
	case 0x26: return sbMakeProVol(_sb.fm);
	case 0x28: return sbMakeProVol(_sb.cda);
	case 0x2e: return sbMakeProVol(_sb.lin);
	case 0x30: return (uint8_t)(_sb.master[0] << 3);
	case 0x31: return (uint8_t)(_sb.master[1] << 3);
	case 0x32: return (uint8_t)(_sb.dac[0] << 3);
	case 0x33: return (uint8_t)(_sb.dac[1] << 3);
	case 0x34: return (uint8_t)(_sb.fm[0] << 3);
	case 0x35: return (uint8_t)(_sb.fm[1] << 3);
	case 0x36: return (uint8_t)(_sb.cda[0] << 3);
	case 0x37: return (uint8_t)(_sb.cda[1] << 3);
	case 0x38: return (uint8_t)(_sb.lin[0] << 3);
	case 0x39: return (uint8_t)(_sb.lin[1] << 3);
	case 0x3a: return (uint8_t)(_sb.mic << 3);
	case 0x80:                                               // IRQ select
		switch (_sb.irq) { case 2: return 0x1; case 5: return 0x2; case 7: return 0x4; case 10: return 0x8; }
		return 0;
	case 0x81: {                                             // DMA select
		uint8_t ret = 0;
		switch (_sb.dma8)  { case 0: ret |= 0x1; break; case 1: ret |= 0x2; break; case 3: ret |= 0x8; break; }
		switch (_sb.dma16) { case 5: ret |= 0x20; break; case 6: ret |= 0x40; break; case 7: ret |= 0x80; break; }
		return ret;
	}
	case 0x82: return (uint8_t)((_sb.pending8 ? 0x1 : 0) | (_sb.pending16 ? 0x2 : 0));
	default:
		if (_sb.mixerIndex >= 0x3b && _sb.mixerIndex <= 0x47) return _sb.unhandled[_sb.mixerIndex];
		return 0x0a;
	}
}

void Stjr86Kernel::sbCtmixerWrite(uint8_t val) {
	switch (_sb.mixerIndex) {
	case 0x00: {                                             // Reset
		_sb.master[0] = _sb.master[1] = _sb.dac[0] = _sb.dac[1] = _sb.fm[0] = _sb.fm[1] = 31;
		break;
	}
	case 0x02: sbSetProVol(_sb.master, (uint8_t)((val & 0xf) | (val << 4))); break;
	case 0x04: sbSetProVol(_sb.dac, val); break;
	case 0x06: sbSetProVol(_sb.fm, (uint8_t)((val & 0xf) | (val << 4))); break;
	case 0x08: sbSetProVol(_sb.cda, (uint8_t)((val & 0xf) | (val << 4))); break;
	case 0x0a: _sb.mic = (uint8_t)(((val & 0x7) << 2) | 1); break;
	case 0x0e: _sb.stereo = (val & 0x2) != 0; _sb.filtered = (val & 0x20) != 0; break;
	case 0x22: sbSetProVol(_sb.master, val); break;
	case 0x26: sbSetProVol(_sb.fm, val); break;
	case 0x28: sbSetProVol(_sb.cda, val); break;
	case 0x2e: sbSetProVol(_sb.lin, val); break;
	case 0x30: _sb.master[0] = val >> 3; break;
	case 0x31: _sb.master[1] = val >> 3; break;
	case 0x32: _sb.dac[0] = val >> 3; break;
	case 0x33: _sb.dac[1] = val >> 3; break;
	case 0x34: _sb.fm[0] = val >> 3; break;
	case 0x35: _sb.fm[1] = val >> 3; break;
	case 0x36: _sb.cda[0] = val >> 3; break;
	case 0x37: _sb.cda[1] = val >> 3; break;
	case 0x38: _sb.lin[0] = val >> 3; break;
	case 0x39: _sb.lin[1] = val >> 3; break;
	case 0x3a: _sb.mic = val >> 3; break;
	case 0x80: _sb.irq = 0xff; if (val & 0x1) _sb.irq = 2; if (val & 0x2) _sb.irq = 5;
		           if (val & 0x4) _sb.irq = 7; if (val & 0x8) _sb.irq = 10; break;
	case 0x81: _sb.dma8 = 0xff; if (val & 0x1) _sb.dma8 = 0; if (val & 0x2) _sb.dma8 = 1;
		           if (val & 0x4) _sb.dma8 = 2; if (val & 0x8) _sb.dma8 = 3;
		           _sb.dma16 = 0; if (val & 0x20) _sb.dma16 = 5;
		           if (val & 0x40) _sb.dma16 = 6; if (val & 0x80) _sb.dma16 = 7; break;
	default:
		if (_sb.mixerIndex >= 0x3b && _sb.mixerIndex <= 0x47) _sb.unhandled[_sb.mixerIndex] = val;
		break;
	}
}

/* DOSBox DSP_FinishReset(): flush, queue the 0xaa self-test answer, state = NORMAL */
void Stjr86Kernel::sbFinishReset() {
	if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = 0xaa; _sb.outUsed++; }
	_sb.dspState = 0;
	_sb.resetWait = 0;
	if (g_audioTrace) audioTraceMsg((long)_vga.hostMs, "SB-DSP-RESET done, 0xaa queued");
}

/* advance the deferred event; called from the ports a DSP driver polls */
void Stjr86Kernel::sbTick() {
	if (_sb.resetWait > 0 && --_sb.resetWait == 0) sbFinishReset();
}

void Stjr86Kernel::sbDspDoReset(uint8_t val) {
	if (((val & 1) != 0) && _sb.dspState != 1) {      // -> DSP_Reset(), state = DSP_S_RESET
		_sb.dspState = 1;
		_sb.cmdLen = 0; _sb.inPos = 0; _sb.dspCmd = 0;
		_sb.outPos = 0;
		_sb.writeBusy = 0;
		_sb.outUsed = 0;
		_sb.pending8 = _sb.pending16 = false;
		_sb.stereo = false;
	} else if (((val & 1) == 0) && _sb.dspState == 1) {   // -> DSP_S_RESET_WAIT (+20us event)
		_sb.dspState = 2;
		_sb.resetWait = _sb.resetDelay;
		if (!_sb.resetWait) sbFinishReset();
	}
}

/* DOSBox DSP_PrepareDMA_New (sblaster.cpp:653).  dmaMode: 2=8-bit, 3=16-bit. */
void Stjr86Kernel::sbDmaStart(int dmaMode, uint32_t length, bool autoinit, bool stereo, bool sign) {
	_dspDma.dmaMode = dmaMode;
	_dspDma.left = _dspDma.total = length;
	_dspDma.autoinit = autoinit;
	_dspDma.stereo = stereo;
	_dspDma.sign = sign;
	_dspDma.mode = 2;                  // MODE_DMA_MASKED
	_dspDma.dmaChan = (dmaMode == 3) ? _sb.dma16 : _sb.dma8;
	_dspDma.irq8 = _dspDma.irq16 = false;
	// DOSBox: sb.dma.rate = (sb.freq * sb.dma.mul) >> SB_SH.  For mono 8-bit/16-bit,
	// mul=1<<SB_SH so rate=freq.  For stereo, mul=2<<SB_SH so rate=2*freq.  Units of
	// total/left/rate/min: SAMPLES (bytes for 8-bit, 16-bit-words for 16-bit).
	int mul = 1;
	if (stereo) mul *= 2;
	_dspDma.rate = _dspDma.freq * mul; // units/sec drained (samples or bytes)
	_dspDma.min = (_dspDma.rate * 3) / 1000;
	_dspDma.lastTickMs = _vga.hostMs > 0 ? (uint64_t)_vga.hostMs : 0;
	_dspDma.fracAcc = 0;
	// Clear DMA mask so we can read from the channel.
	dmaClearMask(_dspDma.dmaChan);
	if (g_audioTrace)
		audioTraceMsg((long)_vga.hostMs,
		              "SB-DMA-START chan=%d mode=%d len=%u auto=%d stereo=%d sign=%d freq=%d lin=%06X page=%02X cnt=%u",
		              _dspDma.dmaChan, dmaMode, length, (int)autoinit, (int)stereo, (int)sign,
		              _dspDma.freq, dmaLinear(_dspDma.dmaChan), _dma.ch[_dspDma.dmaChan].page,
		              _dma.ch[_dspDma.dmaChan].currCnt);
	if (getenv("STJR_DEBUG")) fprintf(stderr,
	    "[sb-dma-start] mode=%d len=%u auto=%d stereo=%d sign=%d freq=%d rate=%d\n",
	    dmaMode, length, (int)autoinit, (int)stereo, (int)sign, _dspDma.freq, _dspDma.rate);
}

/* DOSBox GenerateDMASound (sblaster.cpp:396).  Drains `want` bytes from DMA channel
 * into _audio8/_audio16, decrements left, raises IRQ7 on transfer-complete. */
void Stjr86Kernel::sbAudioDrain(uint64_t hostMs) {
	if (_dspDma.mode != 2 || _dspDma.dmaMode == 0 || _dspDma.left == 0) { _dspDma.lastTickMs = hostMs; return; }
	if (hostMs <= _dspDma.lastTickMs) return;
	uint64_t dtMs = hostMs - _dspDma.lastTickMs;
	_dspDma.lastTickMs = hostMs;
	// bytes to drain: rate bytes/sec * dt ms
	uint64_t want = ((uint64_t)_dspDma.rate * dtMs + _dspDma.fracAcc) / 1000;
	_dspDma.fracAcc = (uint32_t)(((uint64_t)_dspDma.rate * dtMs + _dspDma.fracAcc) % 1000);
	if (want == 0) return;
	if (want > _dspDma.left) want = _dspDma.left;
	if (want == 0) return;
	int chan = _dspDma.dmaChan;
	uint32_t lin = dmaLinear(chan);
	if (g_audioTrace)
		audioTraceMsg((long)_vga.hostMs, "SB-DMA-DRAIN chan=%d n=%u lin=%06X left=%u",
		              chan, (unsigned)want, lin, _dspDma.left - (unsigned)want);
	if (_dspDma.dmaMode == 3) {
		// 16-bit DMA: want = number of 16-bit words (samples).  Bytes to read = 2*want.
		for (uint32_t i = 0; i < want; i++) {
			uint16_t u = (uint16_t)(_cpu->readMem8(lin + i*2) | (_cpu->readMem8(lin + i*2 + 1) << 8));
			int16_t s = _dspDma.sign ? (int16_t)u : (int16_t)(u ^ 0x8000);
			_audio16.push(s);
		}
		dmaAdvance(chan, (uint32_t)(want * 2));   // bytes for dmaAdvance
	} else {
		// 8-bit unsigned: DOSBox maps `(Bit8s)(v ^ 0x80)) << 8` to signed 16-bit.
		for (uint32_t i = 0; i < want; i++) {
			uint8_t u = _cpu->readMem8(lin + i);
			int16_t s = _dspDma.sign ? (int16_t)((int8_t)u << 8) : (int16_t)((int8_t)(u ^ 0x80)) << 8;
			_audio8.push(s);
		}
		dmaAdvance(chan, (uint32_t)want);          // bytes for dmaAdvance (8-bit)
	}
	_dspDma.left -= (uint32_t)want;
	if (_dspDma.left == 0) {
		// 8237 terminal-count + DREQ status bits (real hardware sets TC when the
		// transfer completes; drivers poll port 0x08 bit 5 as a DMA-complete check
		// when they do not trust the IRQ).  Cleared by a write to port 0x08.
		_dma.status |= (uint8_t)((1u << (chan & 3)) | (1u << (4 + (chan & 3))));
		if (g_audioTrace) audioTraceMsg((long)_vga.hostMs, "SB-DMA-DONE chan=%d IRQ7 raised status=%02X", chan, _dma.status);
		// DOSBox: raise IRQ7 (SB_RaiseIRQ(8) for 8-bit, SB_RaiseIRQ(16) for 16-bit)
		if (_dspDma.dmaMode >= 3) { if (!_dspDma.irq16) { _dspDma.irq16 = true; _sb.pending16 = true; _cpu->injectInterrupt(0x0f); } }
		else                       { if (!_dspDma.irq8)  { _dspDma.irq8  = true; _sb.pending8  = true; _cpu->injectInterrupt(0x0f); } }
		if (_dspDma.autoinit) {
			_dspDma.left = _dspDma.total;
		} else {
			_dspDma.mode = 0;     // MODE_NONE
			_dspDma.dmaMode = 0;
		}
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[sb-dma-done] IRQ7 raised (left=0, auto=%d)\n", (int)_dspDma.autoinit);
	}
}

// M6b: PC speaker waveform.  Square wave at _spk.freq (PIT counter 2 reload),
// gated by port 0x61 bits 0 (gate) and 1 (enable).  Samples are emitted at
// kSpkMixerRate (22050 Hz) so the ScummVM mixer can sum them with SB DMA
// samples without further rate conversion.  Amplitude is half of full scale
// to leave headroom when summed with SB.
void Stjr86Kernel::spkAudioDrain(uint64_t hostMs) {
	if (!_spk.lastTickInit) { _spk.lastTickInit = true; _spk.lastTickMs = hostMs; return; }
	if (hostMs < _spk.lastTickMs) { _spk.lastTickMs = hostMs; return; }
	uint64_t dtMs = hostMs - _spk.lastTickMs;
	if (dtMs == 0) return;
	_spk.lastTickMs = hostMs;

	// Reset phase accumulator when frequency changes.
	if (!_spk.phaseInit || _spk.freq != _spkPhaseLastFreq) {
		_spk.phaseAcc = 0;
		_spk.phaseInit = true;
		_spkPhaseLastFreq = _spk.freq;
	}

	bool active = _spk.enabled && _spk.gate && _spk.freq > 0;
	const int amp = 8000;   // square wave amplitude (summed with SB; leave headroom)
	// Total samples to emit = dtMs * kSpkMixerRate / 1000 (with fractional carry).
	uint64_t total = dtMs * (uint64_t)kSpkMixerRate + _spkPhaseRemainder;
	uint32_t n = (uint32_t)(total / 1000);
	_spkPhaseRemainder = (uint32_t)(total % 1000);
	// Phase advance: each sample advances phase by freq/kSpkMixerRate cycles.
	// Use 32.32 fixed: phaseInc = (uint64_t)freq * (1ULL<<32) / kSpkMixerRate.
	uint64_t phaseInc = _spk.freq > 0 ? (((uint64_t)_spk.freq) << 32) / (uint64_t)kSpkMixerRate : 0;
	for (uint32_t i = 0; i < n; i++) {
		int16_t s;
		if (active) {
			// top bit of phase = square half-cycle
			bool hi = (_spk.phaseAcc >> 32) & 1;
			s = hi ? (int16_t)amp : (int16_t)(-amp);
			_spk.phaseAcc += phaseInc;
			// keep accumulator in 64 bits (wrap is fine; we only look at top bits)
		} else {
			s = 0;
		}
		_spkBuf.push(s);
	}
}

void Stjr86Kernel::sbDspDoCommand(uint8_t cmd, const uint8_t *args, int nargs) {
	(void)nargs;
	switch (cmd) {
	case 0x10: {                                  // Direct DAC: one sample
		int16_t s = (int16_t)((int8_t)(args[0] ^ 0x80)) << 8;
		_audio8.push(s);
		break;
	}
	case 0x14: case 0x15: case 0x91:              // Single-cycle 8-bit DMA DAC
		_dspDma.total = 1 + args[0] + (args[1] << 8);
		sbDmaStart(2, _dspDma.total, false, false, false);
		break;
	case 0x1c: case 0x90:                         // Auto-init 8-bit DMA DAC
		if (_dspDma.total == 0) _dspDma.total = 0xffff;
		sbDmaStart(2, _dspDma.total, true, false, false);
		break;
	case 0x24:                                    // Single-cycle 8-bit ADC (we ignore)
		break;
	case 0x40:                                    // Set Timeconstant
		_dspDma.freq = 1000000 / (256 - args[0]);
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[sb-freq] cmd=0x40 tc=%u freq=%d\n", args[0], _dspDma.freq);
		if (_dspDma.mode != 0 && _dspDma.autoinit) sbDmaStart(_dspDma.dmaMode, _dspDma.total, _dspDma.autoinit, _dspDma.stereo, _dspDma.sign);
		break;
	case 0x41: case 0x42:                         // Set output/input sample rate (SB16)
		_dspDma.freq = (args[0] << 8) | args[1];
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[sb-freq] cmd=0x%02X freq=%d\n", cmd, _dspDma.freq);
		break;
	case 0x48:                                    // Set DMA block size (SB16)
		_dspDma.total = 1 + args[0] + (args[1] << 8);
		if (getenv("STJR_DEBUG")) fprintf(stderr, "[sb-blocksize] total=%u\n", _dspDma.total);
		break;
	case 0x74: case 0x76: case 0x16:              // ADPCM (we don't decode; just consume bytes)
		sbDmaStart(2, 1 + args[0] + (args[1] << 8), false, false, false);
		break;
	case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
	case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
	case 0xc0: case 0xc1: case 0xc2: case 0xc3:  case 0xc4: case 0xc5: case 0xc6: case 0xc7:
	case 0xc8: case 0xc9: case 0xca: case 0xcb:  case 0xcc: case 0xcd: case 0xce: case 0xcf: {
		// DOSBox sblaster.cpp:887 - SB16 only, generic 8/16-bit DMA.
		int dmaMode = (cmd & 0x10) ? 3 : 2;
		bool autoinit = (cmd & 0x04) != 0;
		bool stereo = (args[0] & 0x20) != 0;
		bool sign = (args[0] & 0x10) != 0;
		uint32_t length = 1 + args[1] + (args[2] << 8);
		sbDmaStart(dmaMode, length, autoinit, stereo, sign);
		break;
	}
	case 0xd0: case 0xd5:                         // Halt 8-bit / 16-bit DMA
		_dspDma.mode = 3;                          // MODE_DMA_PAUSE
		break;
	case 0xd1: _dspDma.speaker = true; _spk.enabled = true; break;   // Enable speaker
	case 0xd3: _dspDma.speaker = false; _spk.enabled = false; break; // Disable speaker
	case 0xd8:                                    // Speaker status
		if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = _dspDma.speaker ? 0xff : 0x00; _sb.outUsed++; }
		break;
	case 0xd4: case 0xd6:                         // Continue DMA
		if (_dspDma.mode == 3) _dspDma.mode = 2;
		break;
	case 0xd9: case 0xda: _dspDma.autoinit = false; break;  // Exit auto-init
	case 0xe0:                                    // DSP identification (echo ~value)
		if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = (uint8_t)~args[0]; _sb.outUsed++; }
		break;
	case 0xe1:                                    // Get DSP version (SB16 = 4.05)
		if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = 0x04; _sb.outUsed++; }
		if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = 0x05; _sb.outUsed++; }
		break;
	case 0xe3: {                                  // DSP copyright
		static const char copy[] = "Copyright (C) Creative Technology 1992-95. All rights reserved.";
		for (const char *p = copy; *p; ++p) if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = (uint8_t)*p; _sb.outUsed++; }
		if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = 0; _sb.outUsed++; }
		break;
	}
	case 0xe4: _sb.lastval = args[0]; break;       // Write test register (read back via 0xe8)
	case 0xe8: if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = _sb.lastval; _sb.outUsed++; } break;
	case 0xf2: _cpu->injectInterrupt(0x0f); break; // Trigger 8-bit IRQ (SB_RaiseIRQ(8))
	case 0xf8: if (_sb.outUsed < 64) { _sb.outQueue[(_sb.outPos + _sb.outUsed) & 63] = 0; _sb.outUsed++; } break;
	default: break;
	}
}

void Stjr86Kernel::sbDspDoWrite(uint8_t val) {
	if (_sb.dspCmd == 0) {                             // DSP_NO_COMMAND: this is the command byte
		_sb.dspCmd = val;
		_sb.cmdLen = sb16CmdLen[val];
		_sb.inPos = 0;
		if (!_sb.cmdLen) {
			if (getenv("STJR_DEBUG")) fprintf(stderr, "[dsp-cmd] %02X (no args)\n", val);
			_sb.cmds++; _sb.dspCmd = 0; _sb.inPos = 0;
			sbDspDoCommand(val, _sb.inData, 0);
		}
	} else {
		if (_sb.inPos < 8) _sb.inData[_sb.inPos] = val;
		_sb.inPos++;
		if (_sb.inPos >= _sb.cmdLen) {
			if (getenv("STJR_DEBUG")) fprintf(stderr, "[dsp-cmd] %02X args=[%02X %02X %02X]\n",
			    _sb.dspCmd, _sb.inData[0], _sb.inData[1], _sb.inData[2]);
			uint8_t c = _sb.dspCmd;
			_sb.cmds++; _sb.dspCmd = 0; _sb.cmdLen = 0;
			sbDspDoCommand(c, _sb.inData, _sb.inPos);
			_sb.inPos = 0;
		}
	}
}

uint8_t Stjr86Kernel::portRead(uint16_t port) {
	uint8_t v = portReadRaw(port);
	audioTraceInit();
	if (g_audioTrace && audioTraceable(port))
		audioTraceLog((long)_vga.hostMs, port, v, false);
	return v;
}

uint8_t Stjr86Kernel::portReadRaw(uint16_t port) {
	/* 8259A (pic.cpp read_command/read_data).  read_command returns the in-service or
	   request bits - 0 while no IRQ is being serviced, which is the only case a driver
	   polls it in; read_data returns the mask register. */
	switch (port) {
	case 0x020: return 0x00;
	case 0x021: return _picImr[0];
	case 0x0a0: return 0x00;
	case 0x0a1: return _picImr[1];
	/* 8237 DMA address/count readback through the byte flip-flop (DOSBox dma.cpp
	   read_address/read_count: flipFlop ^= 1 first, low byte when now-set).  SB
	   drivers DMA-loopback-test by programming addr/cnt then reading them back; a
	   0xff readback fails the test and the driver silently disables audio. */
	case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: {
		int c = (port >> 1) & 3;
		_dma.flipFlop[0] ^= 1;
		uint16_t v = (port & 1) ? _dma.ch[c].currCnt : _dma.ch[c].currAddr;
		return _dma.flipFlop[0] ? (uint8_t)(v & 0xff) : (uint8_t)(v >> 8);
	}
	case 0x0a: {                                 // mask readback: active bits inverted
		uint8_t m = 0;
		for (int i = 0; i < 4; i++) if (_dma.ch[i].masked) m |= (uint8_t)(1 << i);
		return (uint8_t)(~m & 0x0f);
	}
	case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4: case 0xc5:
	case 0xc6: case 0xc7: case 0xc8: case 0xc9: case 0xca: case 0xcb:
	case 0xcc: case 0xcd: case 0xce: case 0xcf: {
		int c = 4 + ((port - 0xc0) >> 1);
		_dma.flipFlop[1] ^= 1;
		uint16_t v = (port & 1) ? _dma.ch[c].currCnt : _dma.ch[c].currAddr;
		return _dma.flipFlop[1] ? (uint8_t)(v & 0xff) : (uint8_t)(v >> 8);
	}
	case 0xd4: _dma.flipFlop[1] = 0; return 0xff;   // ctrl-1 flip-flop clear (write-only in DOSBox; harmless)
	case 0x060: return _kbd.readPort60();           // 8042 data port (read_p60: drains queue)
	case 0x061: return _kbd.readPort61();           // speaker/timer gate bits
	case 0x064: return _kbd.readPort64();           // 8042 status port (0x1c | hasdata)
	case 0x040: case 0x041: case 0x042: case 0x043:
		return _pit.read(port);                     // 8253 counters 0-2 (0x43 has no read handler -> 0xff)
	case 0x081: return _dma.ch[2].page;
	case 0x082: return _dma.ch[3].page;
	case 0x083: return _dma.ch[1].page;
	case 0x089: return _dma.ch[6].page;
	case 0x08a: return _dma.ch[7].page;
	case 0x08b: return _dma.ch[5].page;
	case 0x008: return _dma.status;                 // DMA status register
	case 0x088: return _dma.status;                 // DMA hi status (ctrl 1)
	default: break;
	}
	if (port >= 0x220 && port <= 0x22f) {
		switch (port - 0x220) {
		case 0x04: return _sb.mixerIndex;                    // MIXER_INDEX
		case 0x05: return sbCtmixerRead();                   // MIXER_DATA
		case 0x06: return 0xff;                              // DSP_RESET: always 0xff
		case 0x0a:                                           // DSP_READ_DATA (DSP_ReadData)
			if (_sb.outUsed) {
				_sb.lastval = _sb.outQueue[_sb.outPos];
				_sb.outPos = (uint8_t)((_sb.outPos + 1) & 63);
				_sb.outUsed--;
			}
			return _sb.lastval;
		case 0x0c:                                           // DSP_WRITE_STATUS
			sbTick();
			if (_sb.dspState == 0) {
				_sb.writeBusy++;
				return (_sb.writeBusy & 8) ? 0xff : 0x7f;
			}
			return 0xff;                            // DSP_S_RESET / DSP_S_RESET_WAIT
		case 0x0e:                                           // DSP_READ_STATUS
			sbTick();
			_sb.pending8 = false;                             // clears the pending 8-bit IRQ
			return _sb.outUsed ? 0xff : 0x7f;
		case 0x0f: _sb.pending16 = false; return 0xff;       // DSP_ACK_16BIT
		default: return 0xff;                                // no handler installed
		}
	}
	if (port >= 0x3b4 && port <= 0x3df) {   // VGA (stjr86vga.h): register file reads
		if (_vga.readHandler(port)) return _vga.read(port);
		return 0xff;                       // no handler installed at this port
	}
	if (port == 0x331) return mpuStubEmpty() ? 0xbf : 0x3f;   // 0x3f = ACK/reply pending on data port
	if (port == 0x330) return mpuStubRead();
	return 0xff;                       // uninstalled port: IO_ReadBlocked returns ~0
}

void Stjr86Kernel::portWrite(uint16_t port, uint8_t val) {
	audioTraceInit();
	if (g_audioTrace && audioTraceable(port))
		audioTraceLog((long)_vga.hostMs, port, val, true);
	switch (port) {
	case 0x021: _picImr[0] = val; return;   // write_data: irqs[i].masked = bit i
	case 0x0a1: _picImr[1] = val; return;
	case 0x020: case 0x0a0: return;         // EOI / ICW: no read-visible state here
	case 0x060: _kbd.writePort60(val); return;
	case 0x064: _kbd.writePort64(val); return;
	case 0x061: {
		// write_p61 (keyboard.cpp): a low->high edge on bit 0 gates the speaker
		// (TIMER_SetGate2) and sets the speaker type; only bits 4/5 are toggled by
		// readPort61, so bit 0 edge detection on the stored value is exact.
		uint8_t old61 = _kbd.port61();
		_kbd.writePort61(val);
		if ((old61 ^ val) & 1) _pit.setGate2((val & 1) != 0);
		_spk.gate = _pit.gate2;
		_spk.enabled = (val & 2) != 0;
		uint32_t cntr = _pit.ctr[2].cntr;
		_spk.freq = cntr ? (int)(StjrPit::PIT_TICK_RATE / cntr) : 0;
		// PCSPEAKER_SetType deferred to the audio phase.
		return;
	}
	// 8237 DMA controller (dma.cpp).  STJR uses DMA 1 (8-bit, SB DSP) and DMA 5
	// (16-bit, SB16 DSP).  We model addr/count/page writes so the DSP DMA engine
	// knows where to read samples from in guest RAM.
	case 0x00: case 0x02: case 0x04: case 0x06: {     // ctrl 0 base/curr addr (channels 0-3)
		int c = (port - 0x00) >> 1; int off = port & 1;
		_dma.flipFlop[0] ^= 1;
		if (_dma.flipFlop[0]) { _dma.ch[c].baseAddr = (_dma.ch[c].baseAddr & 0xff00) | val; _dma.ch[c].currAddr = (_dma.ch[c].currAddr & 0xff00) | val; }
		else                  { _dma.ch[c].baseAddr = (_dma.ch[c].baseAddr & 0x00ff) | (val << 8); _dma.ch[c].currAddr = (_dma.ch[c].currAddr & 0x00ff) | (val << 8); }
		(void)off; return;
	}
	case 0x01: case 0x03: case 0x05: case 0x07: {     // ctrl 0 base/curr count
		int c = (port - 0x01) >> 1;
		_dma.flipFlop[0] ^= 1;
		if (_dma.flipFlop[0]) { _dma.ch[c].baseCnt = (_dma.ch[c].baseCnt & 0xff00) | val; _dma.ch[c].currCnt = (_dma.ch[c].currCnt & 0xff00) | val; }
		else                  { _dma.ch[c].baseCnt = (_dma.ch[c].baseCnt & 0x00ff) | (val << 8); _dma.ch[c].currCnt = (_dma.ch[c].currCnt & 0x00ff) | (val << 8); }
		return;
	}
	case 0x08: _dma.status = 0; return;               // write to status reg: clears TC/DREQ bits
	case 0x0d: _dma.status = 0; _dma.flipFlop[0] = 0; return;   // master clear
	case 0x09: case 0x0a: return;                     // request / single mask
	case 0x0b:                                        // mode register (bit4 = channel disable)
		_dma.mode = val;
		_dma.ch[val & 3].masked = (val & 0x10) != 0;
		return;
	case 0x0c: _dma.flipFlop[0] = 0; return;          // clear byte ptr flip-flop
	case 0x0f: _dma.flipFlop[0] = 0; return;          // master clear flip-flop
	case 0xd4: _dma.flipFlop[1] = 0; return;          // ctrl 1 clear flip-flop (IBM PC/AT)
	case 0xc0: case 0xc2: case 0xc4: case 0xc6: case 0xc8: case 0xca: case 0xcc: case 0xce: {
		// ctrl 1 base/curr addr (channels 4-7); port 0xc0+i*2 maps to channel 4+i
		int c = 4 + ((port - 0xc0) >> 1);
		_dma.flipFlop[1] ^= 1;
		if (_dma.flipFlop[1]) { _dma.ch[c].baseAddr = (_dma.ch[c].baseAddr & 0xff00) | val; _dma.ch[c].currAddr = (_dma.ch[c].currAddr & 0xff00) | val; }
		else                  { _dma.ch[c].baseAddr = (_dma.ch[c].baseAddr & 0x00ff) | (val << 8); _dma.ch[c].currAddr = (_dma.ch[c].currAddr & 0x00ff) | (val << 8); }
		return;
	}
	case 0xc1: case 0xc3: case 0xc5: case 0xc7: case 0xc9: case 0xcb: case 0xcd: case 0xcf: {
		int c = 4 + ((port - 0xc1) >> 1);
		_dma.flipFlop[1] ^= 1;
		if (_dma.flipFlop[1]) { _dma.ch[c].baseCnt = (_dma.ch[c].baseCnt & 0xff00) | val; _dma.ch[c].currCnt = (_dma.ch[c].currCnt & 0xff00) | val; }
		else                  { _dma.ch[c].baseCnt = (_dma.ch[c].baseCnt & 0x00ff) | (val << 8); _dma.ch[c].currCnt = (_dma.ch[c].currCnt & 0x00ff) | (val << 8); }
		return;
	}
	case 0x81: _dma.ch[2].page = val; return;        // DMA page regs (dma.cpp:113)
	case 0x82: _dma.ch[3].page = val; return;
	case 0x83: _dma.ch[1].page = val; return;
	case 0x89: _dma.ch[6].page = val; return;
	case 0x8a: _dma.ch[7].page = val; return;
	case 0x8b: _dma.ch[5].page = val; return;
	case 0x040: case 0x041: case 0x042: case 0x043:
		_pit.write(port, val); return;                // 8253 (0x41 write ignored: DRAM refresh ctr)
	default: break;
	}
	if (port >= 0x220 && port <= 0x22f) {
		switch (port - 0x220) {
		case 0x04: _sb.mixerIndex = val; break;
		case 0x05: sbCtmixerWrite(val); break;
		case 0x06: sbDspDoReset(val); break;
		case 0x02: case 0x03:          // SB16-native DSP write ports (DOSBox write_sb)
		case 0x0c: case 0x0d: case 0x0e:
			if (port == 0x22E) { /* DOSBox: 2-cycle write timing only */ }
			sbDspDoWrite(val);
			break;
		case 0x0f: _sb.pending16 = false; break;   // 0x22F write = 16-bit DMA ack
		default: break;                 // no handler installed: dropped
		}
		return;
	}
	if (port >= 0x3b4 && port <= 0x3df) {   // VGA register writes (0x3da has no write handler)
		_vga.write(port, val);
		return;
	}
	if (port == 0x331) { mpuStubCommand(val); return; }   // commands must queue ACKs (see above)
	if (port == 0x330) return;                            // MIDI data bytes: swallow (no synth)
	/* DMA controller (0x00-0x0f, 0x81-0x83) and PIC (0x20/0x21, 0xa0/0xa1) writes are
	   accepted and ignored; their reads are answered from the recorded port log in
	   replay and return 0xff live (DOSBox installs no handler the game relies on). */
}

} // namespace Startrek

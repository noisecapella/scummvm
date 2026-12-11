/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names
 * are too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.

 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#ifndef RESOURCE_H
#define RESOURCE_H

#include "common/memstream.h"
#include "common/platform.h"
#include "common/str.h"
#include "common/stream.h"

#include "startrek/iwfile.h"

namespace Common {
class MacResManager;
}

namespace StarTrek {

struct ResourceIndex {
	uint32 indexOffset;
	bool foundData;
	uint16 fileCount;
	uint16 uncompressedSize;	// used in the demo
	Common::String fileName;
	int archiveId;			// which archive this entry came from

	ResourceIndex() {
		indexOffset = 0;
		foundData = 0;
		fileCount = 0;
		uncompressedSize = 0;
		fileName = "";
		archiveId = 0;
	}
};

// A single game data archive (e.g. "data", "sentnl"). STJR splits content across a
// main archive plus one archive per episode; ST25 uses only the main archive.
struct Archive {
	Common::String dirName;	// e.g. "data.dir"
	Common::String dataName;	// e.g. "data.001"
	Common::String runName;	// e.g. "data.run"

	Archive() : dirName(""), dataName(""), runName("") {}
	Archive(const Common::String &base) {
		dirName = base + ".dir";
		dataName = base + ".001";
		runName = base + ".run";
	}
};

class Resource {
public:
	Resource(Common::Platform platform, bool isDemo);
	virtual ~Resource();

	Common::List<ResourceIndex> searchIndex(Common::String filename);
	Common::MemoryReadStreamEndian *loadFile(Common::String filename, int fileIndex = 0, bool errorOnNotFound = true);
	Common::MemoryReadStreamEndian *loadBitmapFile(Common::String baseName);

	// Load an additional data archive (main "data" plus per-episode archives for STJR).
	void loadArchive(const Common::String &baseName);
	int findArchive(const Common::String &baseName) const;
	const Archive &archiveAt(int id) const;

	/**
	 * TODO: Figure out what the extra parameters are, and if they're important.
	 */
	Common::MemoryReadStreamEndian *loadFileWithParams(Common::String filename, bool unk1, bool unk2, bool unk3);

	/**
	 * ".txt" files are just lists of strings. This traverses the file to get a particular
	 * string index.
	 */
	Common::String getLoadedText(int textIndex);

	void setTxtFileName(Common::String txtFileName) {
		_txtFilename = txtFileName;
	}

	Common::List<ResourceIndex> _resources;
	Common::List<Archive> _archives;

private:
	void readIndexFile();
	void readArchiveIndex(Archive &archive);
	void readArchiveIndexMac(Archive &archive);
	ResourceIndex getIndex(Common::String filename);
	ResourceIndex getIndexEntry(Common::SeekableReadStream *indexFile);
	Common::MemoryReadStreamEndian *loadSequentialFile(Common::String filename, int fileIndex = 0);
	uint32 getSequentialFileOffset(uint32 offset, int fileIndex, int archiveId);

	//IWFile *_iwFile;
	Common::MacResManager *_macResFork;
	Common::Platform _platform;
	bool _isDemo;
	Common::String _txtFilename;
	//Common::List<ResourceIndex> _resources;
};

} // End of namespace StarTrek

#endif

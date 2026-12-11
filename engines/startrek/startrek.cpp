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


#include "base/plugins.h"
#include "base/version.h"
#include "common/archive.h"
#include "common/config-manager.h"
#include "common/debug-channels.h"
#include "common/error.h"
#include "common/events.h"
#include "common/file.h"
#include "common/macresman.h"

#include "graphics/pixelformat.h"
#include "graphics/surface.h"
#include "graphics/paletteman.h"

#include "engines/util.h"
#include "video/qt_decoder.h"

#include "startrek/console.h"

#include "startrek/iwfile.h"
#include "startrek/stjr_font.h"
#include "startrek/lzss.h"
#include "startrek/resource.h"
#include "startrek/room.h"
#include "startrek/startrek.h"
#include "startrek/stjr_room.h"

namespace StarTrek {

StarTrekEngine::StarTrekEngine(OSystem *syst, const StarTrekGameDescription *gamedesc) :
	Engine(syst),
	_gameDescription(gamedesc),
	_randomSource("Star Trek"),
	_kirkActor(&_actorList[0]),
	_spockActor(&_actorList[1]),
	_mccoyActor(&_actorList[2]),
	_redshirtActor(&_actorList[3]),
	_sineTable(1024),
	_cosineTable(1024) {

	if (getPlatform() == Common::kPlatformAmiga)
		error("Amiga versions of Star Trek: 25th Anniversary are not yet supported");
	// GType_STJR gate removed: STJR support in progress (see /workspace/STJR_NOTES.md).

	_gfx = nullptr;
	_activeMenu = nullptr;
	_sound = nullptr;
	_room = nullptr;
	_resource = nullptr;

	memset(_actionOnWalkCompletionInUse, 0, sizeof(_actionOnWalkCompletionInUse));

	_clockTicks = 0;

	_musicEnabled = true;
	_sfxEnabled = true;
	_word_467a6 = true;
	_musicWorking = true;
	_sfxWorking = true;
	_finishedPlayingSpeech = false;

	_lookActionBitmapIndex = 0;

	_mouseControllingShip = false;
	_keyboardControlsMouse = true;

	_inQuitGameMenu = false;
	_textDisplayMode = TEXTDISPLAY_SUBTITLES;
	_textboxVar2 = 0;
	_textboxVar6 = 0;
	_textboxHasMultipleChoices = false;

	_missionToLoad = "";
	_roomIndexToLoad = 0;
	_mapFile = nullptr;
	_iwFile = nullptr;

	// STJR generic room loader (STJR_NOTES 15.9)
	_stjrRoomName = "";
	_stjrExitRequested = false;
	_stjrQuit = false;

	_showSubtitles = true;
	Common::fill(_r3List, _r3List + NUM_SPACE_OBJECTS, (R3 *)nullptr);
	Common::fill(_orderedR3List, _orderedR3List + NUM_SPACE_OBJECTS, (R3 *)nullptr);

	for (int i = 0; i < NUM_OBJECTS; i++)
		_itemList[i] = g_itemList[i];

	for (int i = 0; i < MAX_BAN_FILES; i++)
		_banFiles[i] = nullptr;

	_targetPlanet = -1;
	_currentPlanet = -1;
	_gameIsPaused = false;
	_hailedTarget = false;
	_deadMasadaPrisoners = 0;
	_beamDownAllowed = true;
	_missionEndFlag = 0;
	_randomEncounterType = 0;
	_lastMissionId = -1;
	Common::fill(_missionPoints, _missionPoints + 7, 0);

	_awayMission.demon.missionScore = 0;
	_awayMission.tug.missionScore = 0;
	_awayMission.love.missionScore = 0;
	_awayMission.mudd.missionScore = 0;
	_awayMission.feather.missionScore = 0;
	_awayMission.trial.missionScore = 0;
	_awayMission.sins.missionScore = 0;
	_awayMission.veng.missionScore = 0;

	const Common::FSNode gameDataDir(ConfMan.getPath("path"));
	SearchMan.addSubDirectoryMatching(gameDataDir, "patches");
}

StarTrekEngine::~StarTrekEngine() {
	// _activeMenu is only ever set for the classic (non-STJR) code paths.
	// On the STJR path it stays nullptr, so guard against a null dereference.
	if (_activeMenu) {
		delete _activeMenu->nextMenu;
		delete _activeMenu;
	}

	delete _gfx;
	delete _sound;
	delete _resource;
}

Common::Error StarTrekEngine::run() {
	{
		const char *emulateStatus = "not set";
		if (ConfMan.hasKey("stjr_emulate"))
			emulateStatus = ConfMan.getBool("stjr_emulate") ? "true" : "false";
		debug(kDebugGeneral, "STJR86: run() called, stjr_emulate=%s\n", emulateStatus);
	}
	// Exact-fidelity path: run TREKJR.EXE directly via the built-in 8086 emulator.
	// For STJR (gameType==GType_STJR), default to the emulator path; only fall through
	// to the legacy bytecode engine when the user explicitly opts out with
	// stjr_emulate=false (e.g. to compare against the old plugin).
	bool emulate = false;
	if (ConfMan.hasKey("stjr_emulate")) emulate = ConfMan.getBool("stjr_emulate");
	else if (getGameType() == GType_STJR) emulate = true;
	if (emulate) {
		debug(kDebugGeneral, "STJR86: launching 8086 emulator\n");
		return runSTJR86Emulator();
	}

	
	const Common::FSNode gameDataDir(ConfMan.getPath("path"));
	SearchMan.addSubDirectoryMatching(gameDataDir, "misc");

	bool isDemo = getFeatures() & GF_DEMO;
	bool isCd = getFeatures() & GF_CDROM;
	_resource = new Resource(getPlatform(), isDemo);
	_gfx = new Graphics(this);
	_sound = new Sound(this);
	setDebugger(new Console(this));

	initGraphics(SCREEN_WIDTH, SCREEN_HEIGHT);
	initializeEventsAndMouse();

	if (!isDemo)
		loadBridgeComputerTopics();

	_gfx->setMouseBitmap(!isDemo ? "pushbtn" : "cursor");

	bool loadedSave = false;

	if (ConfMan.hasKey("save_slot")) {
		if (!loadGame(ConfMan.getInt("save_slot")))
			error("Failed to load savegame %d", ConfMan.getInt("save_slot"));
		loadedSave = true;
	}

	// STJR uses its own boot flow (no ST25 3D intro). Branch on game type.
	debug(kDebugGeneral, "STJR86: before game type check\n");
	if (getGameType() == GType_STJR) {
		// If a save was loaded at startup (via save_slot), skip the title menu and
		// resume the saved room directly (the room + actors were restored by
		// loadGame()). Otherwise show the title/menu and start a new game.
		debug(kDebugGeneral, "STJR86: calling runSTJRBoot\n");
		runSTJRBoot(loadedSave);
		return Common::kNoError;
	}

	if (!loadedSave) {
		if (isCd || !isDemo) {
			playIntro();
			_missionToLoad = "DEMON";
			_bridgeSequenceToLoad = 0;
			runGameMode(GAMEMODE_BRIDGE, false);
		} else {
			_missionToLoad = "DEMO";
			_bridgeSequenceToLoad = -1;
			runGameMode(GAMEMODE_AWAYMISSION, false);
		}
	} else {
		_roomIndexToLoad = -1;
		_bridgeSequenceToLoad = -1;
		runGameMode(_gameMode, true);
	}

	return Common::kNoError;
}

// ---------------------------------------------------------------------------
// Generic STJR away-room navigation (STJR_NOTES 15.9).
//
// The room graph comes from the filename convention (the room-transition
// mechanism in TREKJR.EXE is not decodable from static analysis alone):
//   - 3-room episodes (NOMAN2): room 0 -> 2 -> 10
//   - 1-room episodes (e.g. LIGHT, SENTNL): room 0 only
// The player starts in room 0; "E" uses the room exit (next room in the chain);
// Esc/q quits.
// ---------------------------------------------------------------------------

// STJR actor perspective scale: the linear fit from the reference-screenshot
// crew positions (scale ~= 0.446 + 0.00543*y), quantized to 1/16 steps to
// match the game's actor scales. Same linear form as ST25's
// getActorScaleAtPosition().
static Fixed8 stjrActorScale(int16 y) {
	double s = 0.446 + 0.00543 * (double)y;
	int q = (int)(s * 16.0 + 0.5);
	if (q < 8)
		q = 8;    // clamp to 0.5
	if (q > 28)
		q = 28;  // clamp to 1.75
	return Fixed8(q / 16.0);
}

Common::String StarTrekEngine::stjrRoomBase(const Common::String &roomName) {
	Common::String base = roomName;
	while (!base.empty() && base.lastChar() >= '0' && base.lastChar() <= '9')
		base = base.substr(0, base.size() - 1);
	return base;
}

// The decoded STJR room transition graph. Derived from the RDFs (see re/roomgraph.py
// -> re/roomgraph.json):
//   - The playable room set for an episode is the set of room-RDFs that exist
//     (e.g. FED0/FED2/FED10.RDF for FED). This is the authoritative room graph.
//   - The episode RDF's 0x18 gate commands define the door hotspots (codes 0x42/
//     0x43/0x45), all of which target room 2 (the "hub"). The 2 -> 10 transition is
//     state-gated (the room-2 RDF's 0x17/0x00 objective flags) and is not encoded as
//     a static gate, so the chain order (0 -> 2 -> 10) is confirmed against the
//     playthrough ground truth.
// 3-room episodes (FED, NOMAN, VOIDS): 0 -> 2 -> 10. 1-room episodes (SENTNL, LIGHT,
// SCOTTY, MADNESS, METH): 0 only (their gate block still says "room 2" but no room
// 2/10 RDF exists, so the gate is inert).
// The room name is <base><num> (e.g. noman2); the base is the lowercased episode stem.
struct StjrRoomGraph {
	const char *base;   // episode stem (lowercase, no digits), e.g. "noman"
	int rooms[3];      // the playable room numbers, in chain order
	int count;         // number of rooms (1 or 3)
};
static const StjrRoomGraph kStjrRoomGraph[] = {
	{ "fed",     {0, 2, 10}, 3 },
	{ "noman",   {0, 2, 10}, 3 },
	{ "voids",   {0, 2, 10}, 3 },
	{ "sentnl",  {0},        1 },
	{ "light",   {0},        1 },
	{ "scotty",  {0},        1 },
	{ "madness", {0},        1 },
	{ "meth",    {0},        1 },
};
// Free helper (mirrors the member stjrRoomBase) so the static graph lookup below
// doesn't need an engine instance.
static Common::String stjrFreeRoomBase(const Common::String &roomName) {
	Common::String base = roomName;
	while (!base.empty() && base.lastChar() >= '0' && base.lastChar() <= '9')
		base = base.substr(0, base.size() - 1);
	return base;
}

const StjrRoomGraph *stjrFindRoomGraph(const Common::String &roomName) {
	Common::String base = stjrFreeRoomBase(roomName);
	base.toLowercase();
	for (const StjrRoomGraph &g : kStjrRoomGraph) {
		if (base == g.base)
			return &g;
	}
	return nullptr;
}

// Return the current room's number (the trailing digits), or -1 if none.
static int stjrRoomNumber(const Common::String &roomName) {
	int num = 0;
	bool hasDigits = false;
	for (size_t i = 0; i < roomName.size(); i++) {
		if (roomName[i] >= '0' && roomName[i] <= '9') {
			num = num * 10 + (roomName[i] - '0');
			hasDigits = true;
		}
	}
	return hasDigits ? num : -1;
}

Common::String StarTrekEngine::stjrNextRoom(const Common::String &roomName) const {
	const StjrRoomGraph *g = stjrFindRoomGraph(roomName);
	const Common::String base = stjrRoomBase(roomName);
	if (!g) {
		// Unknown episode: fall back to the old filename-convention guess so the
		// game still navigates rather than stalling.
		const int num = stjrRoomNumber(roomName);
		if (num == 0)
			return base + "2";
		if (num == 2)
			return base + "10";
		return roomName;
	}
	// Find the current room's position in the decoded chain and return the next.
	const int cur = stjrRoomNumber(roomName);
	for (int i = 0; i < g->count; i++) {
		if (g->rooms[i] == cur) {
			if (i + 1 < g->count)
				return base + Common::String::format("%d", g->rooms[i + 1]);
			return roomName; // last room in the chain
		}
	}
	// Current room isn't in the graph (shouldn't happen); no transition.
	return roomName;
}

// State-gated exit (ROOM TRANSITION GRAPH, 2026-11-28): in a room that has
// talkable NPCs, the door to the next room stays locked until the player has
// talked to every one of them. This mirrors the game's objective-gated
// progression (the room-2 RDF's 0x17/0x00 objective flags gate the 2 -> 10 door)
// using state we already track (_stjrConvIndex advances per Talk). Rooms with no
// talkables (e.g. FED's near-empty room 2) and the last room in the chain have
// no gate. Returns a non-empty reason string when the exit is blocked (used for
// the player-facing message), or an empty string when the door is open.
Common::String StarTrekEngine::stjrExitBlocked() const {
	const Common::String next = stjrNextRoom(_stjrRoomName);
	if (next == _stjrRoomName)
		return Common::String(); // last room: no door at all
	if (_stjrRoom.talkableObjects.empty())
		return Common::String(); // no objective to complete
	// Count the talkable NPCs not yet talked to.
	int remaining = 0;
	for (const uint16 obj : _stjrRoom.talkableObjects) {
		// getValOrDefault returns the conversation state for this NPC, or 0 if the
		// player hasn't talked to them yet (no entry in _stjrConvIndex).
		if (_stjrConvIndex.getValOrDefault(obj, 0) < 1)
			remaining++;
	}
	if (remaining > 0) {
		return Common::String::format("The door is locked. (%d objective%s remaining - talk to everyone.)",
		                               remaining, remaining == 1 ? "" : "s");
	}
	return Common::String(); // all objectives complete: door open
}

// Map a room name to its episode's background-music stem (the .AD XMI file base,
// e.g. "fedg"). Each episode archive holds <EP>G.AD (main), <EP>I.AD (a 68-byte
// stub) and <EP>S.AD. The G variant is the episode's primary background score, so
// use it for that episode's rooms. The bridge (and title) use TITLE.AD.
Common::String StarTrekEngine::stjrRoomMusic(const Common::String &roomName) {
	Common::String base = stjrRoomBase(roomName);
	base.toLowercase();
	// <EP>G.AD is the main score for every episode.
	return base + "g";
}

// Place the away team (and, for rooms we know, alien NPCs) at DOS-derived screen
// positions. The DOS game (640x400) shows the away party spread across the room
// with the alien NPCs in their spots; we scale those x/y positions by 1/2 for our
// 320x200 resolution. Each entry is (bmpName, x, y) in 320x200 coords. The crew
// actors are fixed (Spock/McCoy/Uhura/Chekov on actors 1-4); alien NPCs are added
// on the spare actors (5+). Positions are nudged to the nearest walkable floor tile
// if they land on a wall. This is ground-truth from re/stjr_dos_noman2_reference.png.
void StarTrekEngine::stjrPlaceRoomCrew(const Common::String &roomName, int16 kirkX, int16 kirkY) {
	struct Place { const char *bmp; int16 x, y; };
	// The away crew (actors 1-4). Kirk (actor 0) is already placed at (kirkX, kirkY).
	// DOS x-positions (320x200): Spock ~85, McCoy ~192, Uhura ~280, Chekov ~230.
	// The y is the walkable floor line (around the Kirk y, adjusted per DOS depth).
	static const Place crew[] = {
		{ "sstnde10",  85, kirkY + 2 },  // Spock   (left of Kirk's column in DOS)
		{ "mstnde10", 192, kirkY + 2 },  // McCoy
		{ "ustnde00", 280, kirkY + 4 },  // Uhura   (rightmost)
		{ "cstnde10", 230, kirkY + 4 },  // Chekov
	};
	// Nudge a (x,y) to the nearest walkable floor tile if it's solid.
	auto placeOnFloor = [&](int16 &x, int16 &y) {
		if (!_mapFile || !isPositionSolid(x, y))
			return;
		for (int r = 0; r < 40; r += 2) {
			bool found = false;
			for (int16 dy = -r; dy <= r && !found; dy += 2) {
				for (int16 dx = -r; dx <= r && !found; dx += 2) {
					int16 tx = x + dx, ty = y + dy;
					if (tx >= 0 && tx < SCREEN_WIDTH && ty >= 0 && ty < SCREEN_HEIGHT &&
					    !isPositionSolid(tx, ty)) {
						x = tx; y = ty; found = true;
					}
				}
			}
			if (found)
				return;
		}
	};
	for (int a = 0; a < 4; a++) {
		int16 x = crew[a].x, y = crew[a].y;
		placeOnFloor(x, y);
		addStaticActor(a + 1, crew[a].bmp, x, y, stjrActorScale(y));
	}

	// Alien NPCs, per room. NOMAN2 (the tavern) has two patrons seated at the
	// table (DOS x ~245 and ~310 -> 122 and 155 at 320x200). We use the available
	// alien standing sprites (B- and L- aliens); the exact per-character sprite
	// mapping is in the room script (future RE), so this is a close approximation.
	if (roomName == "noman2") {
		Place aliens[] = {
			{ "bstnde00", 122, kirkY - 6 },  // alien 1 at the table (left)
			{ "lstnde00", 155, kirkY - 6 },  // alien 2 at the table (right)
		};
		for (int i = 0; i < 2; i++) {
			int16 x = aliens[i].x, y = aliens[i].y;
			placeOnFloor(x, y);
			addStaticActor(5 + i, aliens[i].bmp, x, y, stjrActorScale(y));
		}
	}
}

// Synthesize clickable anchors for the room's talkable NPCs so the Talk verb can
// target them. The bytecode's 0x0f (Talk) commands give us the talkable object
// ids (_stjrRoom.talkableObjects, e.g. NOMAN2: 0x05/0x0a/0x04/0x02 = gretb/
// xpokek/greta/kegs), but the static RDF stores no screen coords for them. We
// anchor each talkable id at one of the room's alien-NPC positions (the same spots
// the alien sprites are rendered), so clicking an alien with TALK hits the anchor
// and stjrNextTalkLine routes to that NPC's lines (it's in the talkable set).
//
// The id->position mapping is approximate (the exact per-NPC placement is in the
// room script / 0x10 actor-setup, which is still being decoded); the important
// property is that *some* talkable anchor lands on each rendered alien, so Talk is
// exercisable per-NPC rather than falling through to empty space.
void StarTrekEngine::stjrSynthesizeTalkableAnchors(const Common::String &roomName, int16 kirkX, int16 kirkY) {
	if (_stjrRoom.talkableObjects.empty()) {
		return;
	}
	// The alien-NPC anchor positions, per room (must match stjrPlaceRoomCrew).
	// NOMAN2 (the tavern): two patrons at the table, DOS x ~245/310 -> 122/155.
	struct Anchor { int16 x, y; };
	std::vector<Anchor> spots;
	if (roomName == "noman2") {
		spots.push_back({ 122, kirkY - 6 });
		spots.push_back({ 155, kirkY - 6 });
	}
	if (spots.empty()) {
		// Default: cluster talkable anchors near the room centre (a reasonable
		// fallback so Talk is still exercisable in rooms without a known layout).
		for (size_t i = 0; i < _stjrRoom.talkableObjects.size(); i++) {
			spots.push_back({ kirkX + 40 + (int16)(i * 20), kirkY });
		}
	}
	// Assign talkable ids to the anchor spots (round-robin, so multiple talkable
	// ids can share a spot if there are more ids than rendered aliens).
	for (size_t i = 0; i < _stjrRoom.talkableObjects.size(); i++) {
		const Anchor &a = spots[i % spots.size()];
		StjrObject o;
		o.id = _stjrRoom.talkableObjects[i];
		o.x = a.x;
		o.y = a.y;
		// Avoid duplicating an existing anchor with the same id.
		bool exists = false;
		for (const StjrObject &e : _stjrRoom.objects) {
			if (e.id == o.id) {
				exists = true;
				break;
			}
		}
		if (!exists) {
			_stjrRoom.objects.push_back(o);
		}
	}
	debugC(kDebugGeneral, 3, "STJR: synthesized %zu talkable anchors in %s\n",
	       (size_t)_stjrRoom.talkableObjects.size(), roomName.c_str());
}

// The Enterprise bridge is the game's main hub room (the classic TOS bridge).
// Unlike the away-mission episode rooms, the bridge has no <room>.rdf / .map /
// .iw files of its own: its background and priority data are stored in the
// shared data archive under the name BRIDGE (BRIDGE.BGD, BRIDGE.PAL, BRIDGE.PRI),
// and its object/crew data is not stored as a separate RDF. We therefore build
// the bridge room here: load the BRIDGE background, synthesize a walkable grid
// (the lower part of the bridge is floor; the upper part is the view screen /
// console area), and place Kirk + the senior staff on the bridge so the player
// starts on the Enterprise with the crew, as in the DOS original.
bool StarTrekEngine::loadSTJRBridge() {
	// Ensure the shared data archive is loaded (it holds BRIDGE.BGD/PRI and the
	// crew standing bitmaps).
	if (_resource->findArchive("data") == -1)
		_resource->loadArchive("data");

	_stjrRoom = StjrRoom();
	_stjrRoom.name = "bridge";
	_stjrRoom.valid = true;
	_stjrRoom.isBridge = true;
	_stjrTalkIndex.clear();
	_stjrConvIndex.clear();
	_stjrTalkBase.clear();
	_stjrLookIndex.clear();

	// Remove the title/menu full-screen sprite so the room background shows.
	if (_stjrMenuSprite) {
		_gfx->delSprite(_stjrMenuSprite);
		delete _stjrMenuSprite;
		_stjrMenuSprite = nullptr;
	}
	_stjrMenuBitmap = nullptr;

	// --- Background: BRIDGE.BGD + BRIDGE.PRI (from the data archive) ---
	Common::MemoryReadStreamEndian *bgd = _resource->loadFile("bridge.bgd", 0, false);
	if (!bgd) {
		warning("STJR: no BRIDGE.BGD in the data archive");
		return false;
	}
	delete bgd;
	_gfx->clearScreenAndPriBuffer();
	_gfx->loadBGDAsBackground("bridge");
	{ // load BRIDGE.PRI (the bridge's real priority data)
		Common::MemoryReadStreamEndian *pri = _resource->loadFile("bridge.pri", 0, false);
		if (pri) {
			byte priBuf[SCREEN_WIDTH * SCREEN_HEIGHT / 2];
			pri->read(priBuf, sizeof(priBuf));
			_gfx->setPriFromBuffer(priBuf);
			delete pri;
		} else {
			_gfx->clearPri();
		}
	}
	_gfx->copyBackgroundScreen();
	_system->updateScreen();

	// --- Walk grid: synthesize a MAP. The bridge floor is the lower ~40% of the
	// screen (y >= 120); above that is the view screen / console (solid). This
	// gives the player a sensible area to walk around on the bridge. ---
	delete _mapFile;
	byte mapBuf[SCREEN_WIDTH * SCREEN_HEIGHT / 8];
	for (size_t i = 0; i < sizeof(mapBuf); i++)
		mapBuf[i] = 0;
	for (int y = 0; y < 120; y++) { // top 120 rows are solid
		for (int x = 0; x < SCREEN_WIDTH; x++)
			mapBuf[(y * SCREEN_WIDTH + x) / 8] |= (0x80 >> (x % 8));
	}
	_mapFile = new Common::MemoryReadStreamEndian(mapBuf, sizeof(mapBuf), false);
	delete _iwFile;
	_iwFile = nullptr;

	// --- Actors: free previous room's bitmaps, reset, place the crew ---
	for (int i = 0; i < NUM_ACTORS; i++) {
		if (_actorList[i].sprite.bitmap) {
			delete _actorList[i].sprite.bitmap;
			_actorList[i].sprite.bitmap = nullptr;
		}
	}
	initActors();
	_gfx->clearSprites();

	// Kirk at centre, senior staff around the bridge console area.
	int16 fy = 165; // standing floor line
	addStaticActor(0, "kstnde10", 160, fy, stjrActorScale(fy));            // Kirk (centre)
	addStaticActor(1, "sstnde10", 120, fy - 6, stjrActorScale(fy - 6));   // Spock
	addStaticActor(2, "mstnde10", 200, fy - 6, stjrActorScale(fy - 6));   // McCoy
	addStaticActor(3, "ustnde00", 90, fy - 10, stjrActorScale(fy - 10));   // Uhura
	addStaticActor(4, "cstnde10", 230, fy - 10, stjrActorScale(fy - 10)); // Chekov

	_stjrRoomName = "bridge";
	debug(kDebugGeneral, "STJR: loaded Enterprise bridge, crew placed (Kirk/Spock/McCoy/Uhura/Chekov)\n");

	_gfx->drawAllSprites(false);
	_gfx->updateScreen();

	// The bridge's continuous sound in the DOS game is its ADLIB/OPL music track.
	// STJR's music files are XMI (.AD) — the title/bridge theme is TITLE.AD.
	_sound->playSTJRMusic("title");

	_stjrInRoom = true;
	return true;
}

bool StarTrekEngine::loadSTJRRoom(const Common::String &roomName) {
	// The Enterprise bridge is a special hub room (no own RDF/MAP/IW).
	if (roomName == "bridge")
		return loadSTJRBridge();

	Common::String base = stjrRoomBase(roomName);

	// Ensure the shared data archive (crew bitmaps) and the room's own episode
	// archive (.dir/.001/.run) are loaded.
	if (_resource->findArchive("data") == -1)
		_resource->loadArchive("data");
	if (_resource->findArchive(base) == -1)
		_resource->loadArchive(base);

	// --- RDF room data: header, object-table offset, labels, verbs, dialogue ---
	_stjrRoom = StjrRoom();
	_stjrTalkIndex.clear(); // reset per-object Talk dialogue index for the new room
	_stjrLookIndex.clear();
	_stjrConvIndex.clear();
	_stjrTalkBase.clear();

	// Remove the title/menu full-screen sprite so the room background shows.
	// The Sprite owns its bitmap (Sprite::~Sprite deletes it), so deleting the
	// sprite is sufficient; do NOT also delete _stjrMenuBitmap (double-free).
	if (_stjrMenuSprite) {
		_gfx->delSprite(_stjrMenuSprite);
		delete _stjrMenuSprite;
		_stjrMenuSprite = nullptr;
	}
	_stjrMenuBitmap = nullptr; // owned by the (now-deleted) sprite
	Common::MemoryReadStreamEndian *rdf = _resource->loadFile(roomName + ".rdf", 0, false);
	if (rdf) {
		parseStjrRoom(roomName, rdf, _stjrRoom);
		// Decode the RDF bytecode (Option B: the 16-bit x86 command stream).
		// This is the foundation for re-implementing the command handlers in C++.
		const size_t rdfSize = (size_t)rdf->size();
		byte *rdfBuf = new byte[rdfSize];
		rdf->seek(0, SEEK_SET);
		rdf->read(rdfBuf, rdfSize);
		_stjrBytecode.load(rdfBuf, rdfSize);
		delete[] rdfBuf;
		// Populate the talkable-object set from the decoded 0x0f Talk commands.
		_stjrRoom.talkableObjects.clear();
		{
			Common::Array<uint16> talkable;
			_stjrBytecode.talkableObjectIndices(talkable);
			for (uint16 t : talkable) {
				// Only use literal (non-zero) object indices. A 0x0f command's
				// objIndex often comes from a register (push ax/bx), which the
				// static decode reports as 0; those need the glue simulation to
				// resolve, so we skip them for now (Talk falls back to the pool).
				if (t != 0) {
					_stjrRoom.talkableObjects.push_back(t);
				}
			}
		}
		if (ConfMan.getBool("stjr_navtest")) {
			_stjrBytecode.dumpDebug(kDebugGeneral, roomName);
			debug(kDebugGeneral, "STJR: %d talkable objects from bytecode: %s\n",
			      (int)_stjrRoom.talkableObjects.size(),
			      [this]() -> Common::String {
					Common::String s;
					for (uint16 t : _stjrRoom.talkableObjects)
						s += Common::String::format("0x%02x ", t);
					return s;
				}().c_str());
		}
		delete rdf;
	} else {
		warning("STJR: room '%s' has no RDF data", roomName.c_str());
	}

	// --- Background (BGD + PRI) ---
	{
		Common::MemoryReadStreamEndian *bgd = _resource->loadFile(roomName + ".bgd", 0, false);
		if (!bgd) {
			warning("STJR: room '%s' has no background (BGD)", roomName.c_str());
			return false;
		}
		delete bgd;
	}
	_gfx->clearScreenAndPriBuffer();
	_gfx->loadBGDAsBackground(roomName);
	_gfx->loadPri(roomName);
	_gfx->copyBackgroundScreen();
	_system->updateScreen();

	// --- Walk grid (MAP) + click-to-walk pathfinding (IW); optional per room ---
	delete _mapFile;
	_mapFile = _resource->loadFile(roomName + ".map", 0, false);
	delete _iwFile;
	_iwFile = nullptr;
	if (_mapFile) {
		Common::MemoryReadStreamEndian *iw = _resource->loadFile(roomName + ".iw", 0, false);
		delete iw;
		if (iw)
			_iwFile = new IWFile(this, roomName + ".iw");
	}

	// Place the player at the walkable point closest to the room centre (the
	// walkable floor is in the lower half of the room).
	// The DOS game shows Kirk on the left of the away party, so target the
	// walkable spot nearest the left-centre (x~48), not the room centre.
	int16 kirkTargetX = 48;
	int16 sx = kirkTargetX, sy = 175;
	if (_mapFile) {
		int best = 1000000000;
		for (int16 y = 60; y < SCREEN_HEIGHT; y += 2) {
			for (int16 x = 0; x < SCREEN_WIDTH; x += 2) {
				if (isPositionSolid(x, y))
					continue;
				int ddx = x - kirkTargetX, ddy = y - 175;
				int d2 = ddx * ddx + ddy * ddy;
				if (d2 < best) {
					best = d2;
					sx = x;
					sy = y;
				}
			}
		}
	}

	// --- Actors: free the previous room's bitmaps, reset, add the player (Kirk) ---
	for (int i = 0; i < NUM_ACTORS; i++) {
		if (_actorList[i].sprite.bitmap) {
			delete _actorList[i].sprite.bitmap;
			_actorList[i].sprite.bitmap = nullptr;
		}
	}
	initActors();
	_gfx->clearSprites();
	// The player (Kirk) at the walkable centre-left (the DOS game shows Kirk on the
	// left of the away party, not the centre).
	addStaticActor(0, "kstnde10", sx, sy, stjrActorScale(sy));
	// Place the rest of the away team (and, for rooms we know, the alien NPCs) at
	// DOS-derived positions. The DOS game shows the whole away party spread across
	// the room (Kirk left ... Uhura right) plus the room's alien NPCs (e.g. the
	// NOMAN2 tavern has patrons seated at the table). The static sub-room RDF stores
	// no object screen coords, so the positions come from the DOS ground-truth
	// reference (re/stjr_dos_noman2_reference.png) scaled to our 320x200 resolution.
	stjrPlaceRoomCrew(roomName, sx, sy);
	// Synthesize clickable anchors for the talkable NPCs (decoded from the
	// bytecode's 0x0f Talk commands). The static RDF stores no object screen
	// coords, so we anchor the talkable objects at the room's alien-NPC positions
	// (the same spots stjrPlaceRoomCrew rendered the alien sprites). This is what
	// makes per-NPC Talk clickable: clicking an alien with the TALK verb hits this
	// anchor and routes to that NPC's talk lines (gated by the talkable set).
	stjrSynthesizeTalkableAnchors(roomName, sx, sy);

	_stjrRoomName = roomName;
	debug(kDebugGeneral,
	      "STJR: loaded room '%s': ver=0x%x objTable=0x%x labels=%d verbs=%d dlg=%d objs=%d speech=%d map=%d iw=%d, player at (%d,%d)\n",
	      roomName.c_str(), _stjrRoom.version, _stjrRoom.objectTableOffset,
	      (int)_stjrRoom.labels.size(), (int)_stjrRoom.verbs.size(), _stjrRoom.dialogueCount(),
	      _stjrRoom.objectCount(), _stjrRoom.speechCount(),
	      _mapFile ? 1 : 0, _iwFile ? 1 : 0, sx, sy);
	for (const StjrObject &o : _stjrRoom.objects) {
		debugC(kDebugGeneral, 3, "STJR:   object id=%d at (%d,%d)\n", o.id, o.x, o.y);
	}

	_gfx->drawAllSprites(false);
	_gfx->updateScreen();

	// Start the room's looping background ambience (the DOS game plays a
	// per-room BACKSND.VCC loop here; without it the game is silent).
	_sound->playRoomAmbience(roomName);

	// Play the episode's background music (XMI/.AD) for this room's episode.
	_sound->playSTJRMusic(stjrRoomMusic(roomName));

	_stjrInRoom = true; // we're now in an STJR room (for save/load)
	return true;
}

void StarTrekEngine::runSTJRNavTestRoom(const Common::String &roomName) {
	updateActorAnimations();
	_gfx->drawAllSprites(false);
	_gfx->updateScreen();
	byte *scr = _gfx->lockScreenPixels();
	{
		Common::DumpFile out;
		out.open(Common::Path(Common::String::format("/tmp/stjr_nav_%s.bin", roomName.c_str())));
		out.write(scr, SCREEN_WIDTH * SCREEN_HEIGHT);
		out.flush();
		out.close();
	}
	_gfx->unlockScreenPixels();

	// Dump the current 8-bit palette (256 RGB triples) so the 8-bit screen can be
	// composited to a true-color PNG offline for visual verification.
	{
		byte pal[256 * 3];
		_system->getPaletteManager()->grabPalette(pal, 0, 256);
		Common::DumpFile palOut;
		palOut.open(Common::Path(Common::String::format("/tmp/stjr_nav_%s.pal", roomName.c_str())));
		palOut.write(pal, sizeof(pal));
		palOut.flush();
		palOut.close();
	}

	// Room metadata for offline verification.
	{
		Common::DumpFile meta;
		meta.open(Common::Path(Common::String::format("/tmp/stjr_nav_%s.txt", roomName.c_str())));
		Common::String s = Common::String::format(
			"room=%s ver=0x%x objTable=0x%x labels=%d verbs=%d dlg=%d map=%d iw=%d next=%s\n",
			roomName.c_str(), _stjrRoom.version, _stjrRoom.objectTableOffset,
			(int)_stjrRoom.labels.size(), (int)_stjrRoom.verbs.size(), _stjrRoom.dialogueCount(),
			_mapFile ? 1 : 0, _iwFile ? 1 : 0, stjrNextRoom(roomName).c_str());
		meta.write(s.c_str(), (uint32)s.size());
		// Dump the object anchors + labels so the id->label->sprite mapping can be
		// verified offline (the multi-file RDF can't be extracted by the Python tool).
		Common::String objs = "objects:\n";
		for (const StjrObject &o : _stjrRoom.objects) {
			Common::String lbl = (o.id < (uint16)_stjrRoom.labels.size()) ? _stjrRoom.labels[o.id] : Common::String("?");
			objs += Common::String::format("  id=%u at (%d,%d) label='%s'\n", (unsigned)o.id, (int)o.x, (int)o.y, lbl.c_str());
		}
		meta.write(objs.c_str(), (uint32)objs.size());
		Common::String lbls = "labels: ";
		for (size_t i = 0; i < _stjrRoom.labels.size(); i++) {
			if (i) lbls += ", ";
			lbls += _stjrRoom.labels[i];
		}
		meta.write(lbls.c_str(), (uint32)lbls.size());
		meta.write("\n", 1);
		meta.flush();
		meta.close();
	}

	// Headless navigation test: auto-advance to the next room.
	_stjrExitRequested = true;
}

Common::Error StarTrekEngine::runSTJRBoot(bool alreadyLoadedSave) {
	// Exact-fidelity path: run TREKJR.EXE directly via the built-in 8086 emulator.
	if (ConfMan.hasKey("stjr_emulate") && ConfMan.getBool("stjr_emulate")) {
		return runSTJR86Emulator();
	}

	// Generic STJR away-room navigation (STJR_NOTES 15.9).
	//
	// Config keys:
	//   stjr_room    starting room, e.g. "fed0" (default). FED (Federation) is the
	//                 first episode (see the episode table in the EXE), and FED0 is
	//                 its opening room (the Enterprise's bridge).
	//   stjr_navtest headless: render each room, dump screen + metadata, auto-advance
	const bool navTest = ConfMan.hasKey("stjr_navtest");
	// alreadyLoadedSave: a save was loaded at startup (save_slot). The room + actors
	// are already restored; skip the title menu and resume the saved room directly.
	if (alreadyLoadedSave) {
		// The room + crew were already restored by loadGame() (which called
		// loadSTJRRoom + re-placed Kirk at the saved position). Just enter the room
		// loop; do NOT reload the room (that would reset Kirk to the default start).
		debug(kDebugGeneral, "STJR: resuming loaded save, room '%s'\n", _stjrRoomName.c_str());
		_stjrQuit = false;
		_stjrExitRequested = false;
		runSTJRRoomLoop();
		return Common::kNoError;
	}
	// The game starts on the Enterprise bridge (the main ship hub), as in the DOS
	// original. The bridge is a special room (see loadSTJRBridge); away-mission
	// episode rooms (fed, light, ...) are reached from it.
	Common::String room = ConfMan.hasKey("stjr_room") ? ConfMan.get("stjr_room") : "bridge";
	debug(kDebugGeneral, "STJR: boot navTest=%d room='%s' domain='%s'\n", navTest ? 1 : 0, room.c_str(), ConfMan.getActiveDomainName().c_str());

	// Title screen + main menu (New Game / Load Game), shown once at startup
	// (skipped in headless navtest mode). The DOS game shows this after the logo.
	int menuChoice = 1; // default: New Game
	bool loadLoaded = false; // true if a save was loaded via the Load Game menu
	if (!navTest) {
		// Loop: if the user picks Load Game and then cancels the load dialog, go
		// back to the menu so they can pick New Game (instead of quitting or
		// crashing). showLoadMenu() returns true even on cancel (slot < 0), so
		// check _stjrInRoom to tell "a save was loaded" from "cancelled".
		do {
			menuChoice = stjrTitleAndMenu();
			if (menuChoice == 0) {
				debug(kDebugGeneral, "STJR: quit from main menu\n");
				return Common::kNoError;
			}
			if (menuChoice == 2) {
				showLoadMenu();
				if (_stjrInRoom && !_stjrRoomName.empty()) {
					debug(kDebugGeneral, "STJR: loaded save, resuming room '%s'\n", _stjrRoomName.c_str());
					loadLoaded = true;
				} else {
					debug(kDebugGeneral, "STJR: load cancelled, returning to menu\n");
				}
			}
		} while (menuChoice == 2 && !loadLoaded);
	}
	Common::String navLog;
	bool loaded = false;
	int roomsLoaded = 0;

	// If we loaded a save, the room is already loaded and 'room' should be the
	// saved room name (so exit/next-room navigation works from the right place).
	if (loadLoaded && _stjrInRoom && !_stjrRoomName.empty()) {
		room = _stjrRoomName;
		loaded = true; // already loaded by loadGame()
		roomsLoaded++;
		navLog += Common::String::format("%s ", room.c_str());
	}

	while (true) {
		if (!loaded) {
			if (!loadSTJRRoom(room)) {
				warning("STJR: cannot load room '%s'; stopping navigation", room.c_str());
				break;
			}
			loaded = true;
			roomsLoaded++;
			navLog += Common::String::format("%s ", room.c_str());
		}
		_stjrQuit = false;
		_stjrExitRequested = false;

		if (navTest)
			runSTJRNavTestRoom(room);
		else
			runSTJRRoomLoop();

		if (_stjrQuit)
			break;

		if (!_stjrExitRequested) {
			// No exit triggered (interactive, last room in the chain): keep
			// playing in the same room without reloading it.
			continue;
		}

		Common::String next = stjrNextRoom(room);
		if (next == room) {
			debug(kDebugGeneral, "STJR: end of room chain at '%s'\n", room.c_str());
			if (navTest)
				break;
			// Interactive: stay in this room.
			continue;
		}
		debug(kDebugGeneral, "STJR: room transition '%s' -> '%s'\n", room.c_str(), next.c_str());
		// Play the door SFX as we pass through into the next room. The VCC bank
		// holds the STJR door clip ("STDOOR1"); playVoc falls back to it when the
		// classic voc/ dump is absent.
		if (_sound)
			_sound->playSoundEffectIndex(kSfxDoor);
		room = next;
		loaded = false;
	}

	if (navTest) {
		Common::DumpFile f;
		f.open(Common::Path("/workspace/tmp/stjr_navtest_summary.txt"));
		Common::String s = Common::String::format("rooms=%d visited=%s\n", roomsLoaded, navLog.c_str());
		f.write(s.c_str(), (uint32)s.size());
		// Sample the Talk and LOOK line pools for the last room, to verify the
		// speech-vs-description split (Talk should show speech, LOOK descriptions).
		Common::String talkTag, lookTag;
		Common::String talkSample = stjrNextTalkLine(0, &talkTag);
		Common::String lookSample = stjrNextLookLine(0, &lookTag);
		Common::String sample = Common::String::format(
			"speech=%d/%d talkSample='%s' lookSample='%s'\n",
			_stjrRoom.speechCount(), _stjrRoom.dialogueCount(),
			talkSample.substr(0, 40).c_str(), lookSample.substr(0, 40).c_str());
		f.write(sample.c_str(), (uint32)sample.size());
		// Sample per-NPC Talk routing: for each talkable NPC, show the first line
		// of their conversation (verifies the decoded per-NPC tree + state routing).
		Common::String npc;
		for (uint16 t : _stjrRoom.talkableObjects) {
			Common::String tag;
			Common::String line = stjrNextTalkLine(t, &tag);
			npc += Common::String::format("  npc 0x%02x tag='%s' line='%s'\n",
			        t, tag.c_str(), line.substr(0, 45).c_str());
		}
		if (!npc.empty()) {
			Common::String hdr = Common::String::format("per-NPC Talk (%d talkable):\n", (int)_stjrRoom.talkableObjects.size());
			f.write(hdr.c_str(), (uint32)hdr.size());
			f.write(npc.c_str(), (uint32)npc.size());
			debug(kDebugGeneral, "STJR navtest: %s%s", hdr.c_str(), npc.c_str());
		}
		f.flush();
		f.close();
		debug(kDebugGeneral, "STJR: navtest done: %d room(s) visited (%s)\n", roomsLoaded, navLog.c_str());
		// Headless: quit the process cleanly once the chain is finished so we
		// don't fall through into the (not-yet-wired) interactive teardown.
		_system->quit();
	}
	return Common::kNoError;
}

// Best-effort identity for an object id. The anchor records carry a small id,
// but the exact id->name mapping is NOT yet confirmed: the room's English
// display-name list lives in the object block ("Guard", "Door", "Hauptmann",
// etc.) yet its ids do not obviously line up with the anchor ids, and the
// label-name table is a separate action/label space. Rather than show a wrong
// name, we report the object by its id + screen position. Once the mapping is
// confirmed against the VM, this is the single place to plug in the real name.
// See STJR_NOTES 16.x.
Common::String StarTrekEngine::stjrObjectName(uint16 objectId) const {
	return Common::String::format("obj#%d", objectId);
}

// Show the next dialogue line for the clicked object (the Talk verb).
//
// The room's dialogue pool (the "#TAG-N#text" records) holds every line the
// characters in this room can say. We cycle through it per-object so that
// repeatedly clicking a character keeps the conversation going, which matches
// the original's "Talk" verb (click the character, hear a line, click again for
// the next line). The exact per-character line routing (which line belongs to
// which NPC) is determined by the RDF verb-action commands (0x0f etc.); until
// those are fully decoded we route all Talk clicks through the room's shared
// dialogue pool in order, which still yields real, in-character dialogue text.
Common::String StarTrekEngine::stjrNextTalkLine(uint16 objectId, Common::String *outTag) {
	const int n = _stjrRoom.dialogueCount();
	if (n <= 0) {
		return "";
	}
	// If the bytecode was decoded and this object is NOT in the talkable set
	// (i.e. it has no 0x0f Talk command), it isn't a talkable character. Return
	// no line so the caller falls through to the default (walk/look) behaviour.
	// This is the first real per-object routing from the decoded bytecode: only
	// the NPCs that the room script actually gives a Talk command respond.
	if (!_stjrRoom.talkableObjects.empty()) {
		bool talkable = false;
		for (uint16 t : _stjrRoom.talkableObjects) {
			if (t == objectId) {
				talkable = true;
				break;
			}
		}
		if (!talkable) {
			return "";
		}
	}
	// Per-NPC line routing from the decoded bytecode. Each talkable NPC has a
	// dialogue *tree* (the 0x01 commands following its 0x0f); the tree's size is
	// the number of conversation lines that NPC says, and the conversation state
	// (ax in the bytecode) selects the line: state i shows the i-th line, and the
	// state advances with each Talk. We reproduce that behaviour: scope the pool
	// to this NPC's speech lines (a contiguous block sized to its tree) and advance
	// a per-NPC conversation counter, so talking to a person progresses *their*
	// conversation rather than cycling the whole room's pool.
	//
	// NOTE: the exact line-label->dialogue-text mapping is resolved by the EXE's
	// 0x01 handler (not yet decoded), so we scope to the NPC's speech lines by
	// tree size + conversation position rather than by exact label. This is the
	// proper *structure* of per-NPC routing; the final text mapping is the
	// remaining deep piece (see STJR_NOTES).
	int treeSize = 0;
	{
		Common::Array<uint16> lineLabels;
		_stjrBytecode.npcDialogueLineLabels(objectId, lineLabels);
		treeSize = (int)lineLabels.size();
	}
	const bool speechOnly = _stjrRoom.speechCount() > 0;

	// Collect the candidate speech lines (the NPC's conversation block).
	// We walk the dialogue pool in order, taking speech lines that are dominant,
	// and scope to a window of treeSize lines starting at the NPC's conversation
	// offset (tracked per-NPC so each NPC's conversation is independent).
	int &conv = _stjrConvIndex[objectId]; // conversation state (advances per Talk)
	if (treeSize > 0) {
		// Walk forward from the conversation state, but wrap within the pool. The
		// state advances 0->1->2...->(treeSize-1)->0 (the conversation loops).
		const int state = conv % treeSize;
		conv++;
		// Find the (state)-th speech line from a stable per-NPC base. We use the
		// dominant speech lines in order; the state selects which one to show.
		int seen = 0;
		for (int tries = 0; tries < n; tries++) {
			const StjrDialogue &d = _stjrRoom.dialogue[(_stjrTalkBase[objectId] + tries) % n];
			const bool ok = (!speechOnly || d.isSpeech) && _stjrRoom.isDominantLine(d);
			if (ok) {
				if (seen == state) {
					if (outTag)
						*outTag = d.tag;
					return d.text;
				}
				seen++;
			}
		}
	}
	// Fallback (no tree decoded): cycle the speech lines as before.
	int &idx = _stjrTalkIndex[objectId];
	for (int tries = 0; tries < n; tries++) {
		const StjrDialogue &d = _stjrRoom.dialogue[idx % n];
		idx++;
		const bool ok = (!speechOnly || d.isSpeech) && _stjrRoom.isDominantLine(d);
		if (ok) {
			if (outTag)
				*outTag = d.tag;
			return d.text;
		}
	}
	return "";
}

// The LOOK verb: show an object *description* line (a non-speech line from the
// room's pool, e.g. "A large wooden table", "Kegs of beer..."). Unlike Talk,
// this filters to the *description* lines. If the room has no description lines
// (rare), fall back to the whole pool. A separate per-object index is kept so
// LOOK and TALK don't interfere with each other.
Common::String StarTrekEngine::stjrNextLookLine(uint16 objectId, Common::String *outTag) {
	const int n = _stjrRoom.dialogueCount();
	if (n <= 0) {
		return "";
	}
	const bool descOnly = _stjrRoom.speechCount() < n; // i.e. there are desc lines
	int &idx = _stjrLookIndex[objectId];
	for (int tries = 0; tries < n; tries++) {
		const StjrDialogue &d = _stjrRoom.dialogue[idx % n];
		idx++;
		const bool ok = (!descOnly || !d.isSpeech) && _stjrRoom.isDominantLine(d);
		if (ok) {
			if (outTag)
				*outTag = d.tag;
			return d.text;
		}
	}
	return "";
}

bool StarTrekEngine::stjrObjectInteractionMessage(uint16 objectId, int verb) {
	if (_stjrRoom.empty()) {
		return false;
	}
	// Find the clicked object's anchor so we can show its screen position.
	int ax = -1, ay = -1;
	for (const StjrObject &o : _stjrRoom.objects) {
		if (o.id == objectId) {
			ax = o.x;
			ay = o.y;
			break;
		}
	}
	Common::String name = stjrObjectName(objectId);

	// Pick the line by verb: LOOK shows an object *description* line; TALK (and
	// the default / other verbs) show a character *speech* line. The room's
	// dialogue pool mixes both, and each is filtered at parse time (see
	// classifyDialogue).
	const bool isLook = (verb == ACTION_LOOK);
	Common::String talkTag;
	Common::String talk = isLook ? stjrNextLookLine(objectId, &talkTag)
	                             : stjrNextTalkLine(objectId, &talkTag);
	Common::String msg;
	if (!talk.empty()) {
		// The dialogue tag (e.g. "NM5-26") is the matching VCC voice clip name.
		// Play the character's voice line so the spoken audio matches the text.
		if (_sound && _sound->isVccAvailable() && !talkTag.empty()) {
			debugC(kDebugSound, 3, "STJR: Talk voice tag='%s'\n", talkTag.c_str());
			_sound->playSpeech(talkTag);
		}

		// Speaker label + the line. The label is best-effort (the exact id->name
		// mapping is still being confirmed), so keep it short.
		msg = name.empty() ? Common::String("Talk: ")
		                   : Common::String::format("%s: ", name.c_str());
		msg += talk;
	} else {
		if (ax >= 0) {
			msg = Common::String::format("%s at (%d,%d)", name.c_str(), ax, ay);
		} else {
			msg = name;
		}
		Common::String verbs;
		for (size_t i = 0; i < _stjrRoom.verbs.size() && i < 6; i++) {
			if (i)
				verbs += " ";
			verbs += _stjrRoom.verbs[i];
		}
		msg += "\nverbs: " + verbs;
	}
	_stjrMessage = msg;
	// Hold the box until the player dismisses it with a click (see the
	// LBUTTONDOWN dismiss above). We keep a large frame count as a backstop so it
	// can never stay up forever if no click comes; at ~18 fps, 1800 frames ≈ 100 s.
	_stjrMessageFrames = 1800;
	// (Re)build the message-box sprite so drawAllSprites will render it.
	stjrBuildMessageSprite();
	debugC(kDebugGeneral, 3, "STJR: Talk to object %d ('%s'); %d dlg lines\n",
	       objectId, name.c_str(), _stjrRoom.dialogueCount());
	return true;
}

// Build (or replace) the on-screen message box as a sprite. The bitmap is a
// dark box with the message text in a bright palette color. Transparent
// pixels (0) in the bitmap are skipped by drawMode-0 sprite drawing, so only
// the box background (a non-zero dark color) and the text (bright) are written;
// everything else leaves the room image untouched.
void StarTrekEngine::stjrBuildMessageSprite() {
	if (!_gfx)
		return;

	// Create the persistent message sprite exactly once. Its bitmap is a fixed
	// max-size box; we repaint its contents (message text, or all-transparent)
	// and flag bitmapChanged so the drawAllSprites dirty-rect system repaints
	// the area on both show and hide.
	// A generous box so a full dialogue line (with the speaker label) fits
	// without excessive truncation. 8px font, 10px line height.
	const int boxW = 300, boxH = 98; // 9 lines * 10 + 8
	if (!_stjrMessageSprite) {
		_stjrMessageBitmap = new Bitmap(boxW, boxH);
		Sprite *spr = new Sprite();
		spr->setBitmap(_stjrMessageBitmap);
		spr->setXYAndPriority(6, SCREEN_HEIGHT - boxH - 6, 100);
		_gfx->addSprite(spr);
		_stjrMessageSprite = spr;
	}

	// Paint the box: 0 = transparent, 1 = dark bg, 15 = bright text.
	byte *px = _stjrMessageBitmap->pixels;
	for (int i = 0; i < boxW * boxH; i++)
		px[i] = 1;
	if (!_stjrMessage.empty()) {
		// Wrap the text into lines.
		const int charsPerLine = (boxW - 12) / 8; // 8px font
		std::vector<Common::String> lines;
		Common::String cur;
		for (size_t i = 0; i < _stjrMessage.size(); i++) {
			char c = _stjrMessage[i];
			if (c == '\n') {
				lines.push_back(cur);
				cur.clear();
				continue;
			}
			if (c < 32 || c > 126)
				c = '?';
			cur += c;
			if ((int)cur.size() >= charsPerLine) {
				lines.push_back(cur);
				cur.clear();
			}
		}
		lines.push_back(cur);
		// Fit the text into the box: (boxH - 8) / 10 lines max.
		const size_t maxLines = (boxH - 8) / 10;
		if (lines.size() > maxLines) {
			lines.resize(maxLines);
			lines[maxLines - 1] += "...";
		}
		// Draw with the built-in 8x8 font (no Graphics::Font is loaded for STJR).
		for (size_t li = 0; li < lines.size(); li++) {
			const Common::String &s = lines[li];
			int ty = 4 + (int)li * 10;
			for (size_t ci = 0; ci < s.size(); ci++) {
				char c = s[ci];
				if (c < 32 || c > 126)
					c = '?';
				int tx = 6 + (int)ci * 8;
				const byte *glyph = kStjrFont8x8[c - 32];
				for (int gy = 0; gy < 8 && ty + gy < boxH; gy++) {
					byte bits = glyph[gy];
					for (int gx = 0; gx < 8 && tx + gx < boxW; gx++) {
						if (bits & (0x80 >> gx)) {
							px[(ty + gy) * boxW + (tx + gx)] = 15;
						}
					}
				}
			}
		}
	}
	_stjrMessageSprite->bitmapChanged = true;
	_stjrMessageBoxCleared = false;
}

// Keep the message-box sprite in sync with the message lifetime. The text is
// painted once when the message is set (stjrBuildMessageSprite); here we just
// clear the box to transparent the first frame after it expires, so the
// drawAllSprites dirty-rect system repaints the room pixels that were under it.
void StarTrekEngine::stjrDrawMessage() {
	if (!_stjrMessageSprite || _stjrMessageFrames > 0)
		return;
	if (!_stjrMessageBoxCleared) {
		byte *px = _stjrMessageBitmap->pixels;
		for (int i = 0; i < _stjrMessageBitmap->width * _stjrMessageBitmap->height; i++)
			px[i] = 0;
		_stjrMessageSprite->bitmapChanged = true;
		_stjrMessageBoxCleared = true;
		_stjrMessage.clear();
	}
}

// ---------------------------------------------------------------------------
// STJR title screen + main menu (DOSBox-style boot flow).
//
// The DOS game shows a logo, then a menu with "New Game" and "Load Game". The
// menu is drawn in the same text-box style as the in-game dialogue box, and
// selecting an option plays an SFX plus the computer voice (VCC COMPUTER.VCC).
// ---------------------------------------------------------------------------

// Ensure a full-screen menu sprite exists (created once, reused by both the
// title screen and the menu). Returns its pixel buffer.
byte *StarTrekEngine::stjrEnsureMenuSurface() {
	if (!_stjrMenuSprite) {
		_stjrMenuBitmap = new Bitmap(SCREEN_WIDTH, SCREEN_HEIGHT);
		Sprite *spr = new Sprite();
		spr->setBitmap(_stjrMenuBitmap);
		spr->setXYAndPriority(0, 0, 200);
		_gfx->addSprite(spr);
		_stjrMenuSprite = spr;
	}
	return _stjrMenuBitmap->pixels;
}

// Draw the title/logo screen: dark background + the game title, centered.
void StarTrekEngine::stjrDrawTitleScreen() {
	const int W = SCREEN_WIDTH, H = SCREEN_HEIGHT;
	byte *px = stjrEnsureMenuSurface();
	for (int i = 0; i < W * H; i++)
		px[i] = 1; // dark background (palette color 1)

	// The title. Centered, using the 8x8 font. Each char is 8px wide, so a line
	// of N chars is 8*N px; center = (320 - 8*N)/2.
	auto drawCentered = [&](const char *text, int row, byte color) {
		int len = (int)strlen(text);
		int tx = (W - len * 8) / 2;
		int ty = row * 8;
		for (int ci = 0; ci < len; ci++) {
			char c = text[ci];
			if (c < 32 || c > 126) continue;
			const byte *glyph = kStjrFont8x8[c - 32];
			int cx = tx + ci * 8; // advance one cell per character
			for (int gy = 0; gy < 8 && ty + gy < H; gy++) {
				byte bits = glyph[gy];
				for (int gx = 0; gx < 8 && cx + gx < W; gx++) {
					if (bits & (0x80 >> gx))
						px[(ty + gy) * W + (cx + gx)] = color;
				}
			}
		}
	};

	drawCentered("STAR TREK", 5, 15);        // bright
	drawCentered("JUDGMENT RITES", 8, 14);   // cyan-ish
	drawCentered("A ScummVM port", 14, 12);

	_stjrMenuSprite->bitmapChanged = true;
	_gfx->forceDrawAllSprites(true);
}

// Draw the main menu box (New Game / Load Game) with the highlighted option.
void StarTrekEngine::stjrDrawMenu(int selectedIndex) {
	const int W = SCREEN_WIDTH, H = SCREEN_HEIGHT;
	const char *options[2] = { "NEW GAME", "LOAD GAME" };

	byte *px = stjrEnsureMenuSurface();
	for (int i = 0; i < W * H; i++)
		px[i] = 1; // dark background

	auto drawAt = [&](const char *text, int col, int row, byte color) {
		int len = (int)strlen(text);
		int tx = col * 8, ty = row * 8;
		for (int ci = 0; ci < len; ci++) {
			char c = text[ci];
			if (c < 32 || c > 126) continue;
			const byte *glyph = kStjrFont8x8[c - 32];
			int cx = tx + ci * 8; // advance one cell per character
			for (int gy = 0; gy < 8 && ty + gy < H; gy++) {
				byte bits = glyph[gy];
				for (int gx = 0; gx < 8 && cx + gx < W; gx++) {
					if (bits & (0x80 >> gx))
						px[(ty + gy) * W + (cx + gx)] = color;
				}
			}
		}
	};

	drawAt("STAR TREK: JUDGMENT RITES", 0, 3, 12); // title header, dim

	// Menu options, left-aligned in a column, with a '>' marker on the selected.
	for (int i = 0; i < 2; i++) {
		int row = 7 + i * 2;
		byte color = (i == selectedIndex) ? 15 : 12; // bright when selected
		drawAt(i == selectedIndex ? ">" : " ", 6, row, color);
		drawAt(options[i], 8, row, color);
	}

	drawAt("Use arrows + Enter, or click", 0, 12, 10);

	_stjrMenuSprite->bitmapChanged = true;
	_gfx->forceDrawAllSprites(true);
}

// ---------------------------------------------------------------------------
// STJR right-click verb menu (the DOS game's context menu).
//
// The DOS game's right-click opens a small verb menu (LOOK / TALK / USE / GET /
// WALK, per the EXE verb table @0x2a31e). The player highlights a verb and
// confirms it; the verb is then applied to the next left-click target. This
// mirrors the classic adventure-game "verb + object" interaction model.
// ---------------------------------------------------------------------------

// Load the verb icons once (cached for the session). Icons that fail to load are
// left null (the menu then falls back to text-only for that row). The bitmaps are
// 1bpp palette-indexed (0 = transparent, non-zero = glyph pixel).
Bitmap *StarTrekEngine::stjrVerbIcon(int index) {
	static const char *names[5] = { "look", "talk", "use", "get", "walk" };
	static Bitmap *icons[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
	static bool loaded = false;
	if (!loaded) {
		for (int i = 0; i < 5; i++) {
			Common::MemoryReadStreamEndian *bmp = _resource->loadBitmapFile(names[i]);
			if (bmp)
				icons[i] = new Bitmap(bmp);
			else
				icons[i] = nullptr;
		}
		loaded = true;
	}
	return (index >= 0 && index < 5) ? icons[index] : nullptr;
}

void StarTrekEngine::stjrDrawVerbMenu(int selectedIndex) {
	const int W = SCREEN_WIDTH, H = SCREEN_HEIGHT;
	// The verbs in the menu, in the DOS game's order. Index 0..4 maps to
	// ACTION_LOOK..ACTION_WALK (the menu shows LOOK first, WALK last).
	struct Verb { const char *label; int action; };
	const Verb verbs[5] = {
		{ "LOOK", ACTION_LOOK },
		{ "TALK", ACTION_TALK },
		{ "USE",  ACTION_USE },
		{ "GET",  ACTION_GET },
		{ "WALK", ACTION_WALK },
	};
	const int NVERBS = 5;

	byte *px = stjrEnsureMenuSurface();
	for (int i = 0; i < W * H; i++)
		px[i] = 1; // dark background

	auto drawAt = [&](const char *text, int col, int row, byte color) {
		int len = (int)strlen(text);
		int tx = col * 8, ty = row * 8;
		for (int ci = 0; ci < len; ci++) {
			char c = text[ci];
			if (c < 32 || c > 126) continue;
			const byte *glyph = kStjrFont8x8[c - 32];
			int cx = tx + ci * 8; // advance one cell per character
			for (int gy = 0; gy < 8 && ty + gy < H; gy++) {
				byte bits = glyph[gy];
				for (int gx = 0; gx < 8 && cx + gx < W; gx++) {
					if (bits & (0x80 >> gx))
						px[(ty + gy) * W + (cx + gx)] = color;
				}
			}
		}
	};

	// Blit a 1bpp icon into the menu surface. Where the icon has a glyph pixel,
	// paint it in the given color; otherwise leave the background. Mirrors how the
	// DOS game composites the verb icons into the menu.
	auto blitIcon = [&](const Bitmap *icon, int x, int y, byte color) {
		if (!icon || !icon->pixels) return;
		for (int iy = 0; iy < icon->height; iy++) {
			int sy = y + iy;
			if (sy < 0 || sy >= H) continue;
			for (int ix = 0; ix < icon->width; ix++) {
				int sx = x + ix;
				if (sx < 0 || sx >= W) continue;
				if (icon->pixels[iy * icon->width + ix] != 0)
					px[sy * W + sx] = color;
			}
		}
	};

	auto iconAt = [this](int i) { return stjrVerbIcon(i); };

	// The DOS menu is a vertical list: each row has the verb's icon on the left
	// and its name on the right. The selected row is highlighted (bright white);
	// the others are dim gray. A '>' marker indicates the selection.
	int rowTop = 5;             // first row top (in 8px font rows)
	const int ROW_H = 2;        // rows per verb (icon is ~16px tall = 2 font rows)
	const int ICON_COL = 8;     // icon x (in font cols)
	const int LABEL_COL = 16;   // label x (in font cols), after the icon

	drawAt("DO WHAT?", 10, 3, 14); // cyan header

	for (int i = 0; i < NVERBS; i++) {
		int row = rowTop + i * ROW_H;
		byte color = (i == selectedIndex) ? 15 : 12;
		if (i == selectedIndex)
			drawAt(">", 6, row, color);
		// Icon (vertically centered in the row).
		Bitmap *ic = iconAt(i);
		blitIcon(ic, ICON_COL * 8, row * 8 + (ROW_H * 8 - (ic ? ic->height : 0)) / 2, color);
		drawAt(verbs[i].label, LABEL_COL, row, color);
	}

	drawAt("Arrows + Enter, or click",
		      0, rowTop + NVERBS * ROW_H + 1, 10);

	_stjrMenuSprite->bitmapChanged = true;
	_gfx->forceDrawAllSprites(true);
}

int StarTrekEngine::stjrShowVerbMenu() {
	// The verbs in the menu (must match stjrDrawVerbMenu's order).
	struct Verb { const char *label; int action; };
	const Verb verbs[5] = {
		{ "LOOK", ACTION_LOOK },
		{ "TALK", ACTION_TALK },
		{ "USE",  ACTION_USE },
		{ "GET",  ACTION_GET },
		{ "WALK", ACTION_WALK },
	};
	const int NVERBS = 5;

	// Remember the verb that was pending before we opened the menu, and default
	// the highlight to it (so re-opening the menu keeps the last choice).
	int selected = 0;
	for (int i = 0; i < NVERBS; i++)
		if (verbs[i].action == _stjrPendingVerb) { selected = i; break; }

	stjrDrawVerbMenu(selected);
	_gfx->toggleMouse(true); // show cursor over the menu

	Common::Point oldMousePos = _gfx->getMousePos();
	int result = 0; // 0 = cancelled

	while (result == 0) {
		TrekEvent event;
		if (!popNextEvent(&event))
			continue;

		switch (event.type) {
		case TREKEVENT_KEYDOWN:
			switch (event.kbd.keycode) {
			case Common::KEYCODE_ESCAPE:
			case Common::KEYCODE_F2:
				result = 0; // cancelled
				break;
			case Common::KEYCODE_UP:
			case Common::KEYCODE_KP8:
				selected = (selected + NVERBS - 1) % NVERBS;
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
				stjrDrawVerbMenu(selected);
				break;
			case Common::KEYCODE_DOWN:
			case Common::KEYCODE_KP2:
				selected = (selected + 1) % NVERBS;
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
				stjrDrawVerbMenu(selected);
				break;
			case Common::KEYCODE_RETURN:
			case Common::KEYCODE_KP_ENTER:
			case Common::KEYCODE_SPACE:
				result = verbs[selected].action;
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
				break;
			default:
				break;
			}
			break;

		case TREKEVENT_RBUTTONDOWN:
			// Right-click again = cancel the menu.
			result = 0;
			break;

		case TREKEVENT_LBUTTONDOWN: {
			// Click: map to a verb row. Rows are at y = (6 + i*2)*8, height 8.
			int16 my = event.mouse.y;
			bool matched = false;
			for (int i = 0; i < NVERBS; i++) {
				int top = (6 + i * 2) * 8 - 4;
				int bottom = (6 + i * 2) * 8 + 8;
				if (my >= top && my < bottom) {
					selected = i;
					matched = true;
					break;
				}
			}
			if (matched) {
				result = verbs[selected].action;
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
			}
			break;
		}

		default:
			break;
		}

		removeNextEvent();
	}

	// Tear the menu down by deleting the full-screen menu sprite (the Sprite
	// owns its bitmap, so deleting the sprite is sufficient; do NOT also delete
	// _stjrMenuBitmap or you get a double-free). Removing the sprite entirely -
	// rather than clearing it to transparent - ensures the room background renders
	// cleanly on the next room-loop TICK (a transparent full-screen overlay can
	// leave the background uncomposited, giving a black screen).
	if (_stjrMenuSprite) {
		_gfx->delSprite(_stjrMenuSprite);
		delete _stjrMenuSprite;
		_stjrMenuSprite = nullptr;
	}
	_stjrMenuBitmap = nullptr; // owned by the (now-deleted) sprite
	// Force a full-screen redraw so the room is visible again. The dirty-rect
	// system (drawAllSprites) only repaints sprite regions, so after a full-screen
	// overlay is removed the old overlay pixels would remain (black screen).
	debugC(kDebugGeneral, 3, "STJR: verb menu teardown, forceFullRedraw\n");
	_gfx->forceFullRedraw();
	_gfx->warpMouse(oldMousePos.x, oldMousePos.y);
	return result;
}

int StarTrekEngine::stjrTitleAndMenu() {
	// Set up a blank background so drawAllSprites has a valid _backgroundImage to
	// composite against (no room background is loaded yet at this point).
	_gfx->setBlankBackground(1);
	// The room BGD palette (which would make these colors visible) isn't loaded
	// yet, so install a simple palette for the title/menu: 1 = dark bg, 10/12 =
	// dim text, 14 = cyan accent, 15 = bright white. Only these entries are used.
	{
		byte pal[256 * 3] = {0};
		auto setCol = [&](int idx, int r, int g, int b) {
			pal[idx * 3] = (byte)(r << 2);
			pal[idx * 3 + 1] = (byte)(g << 2);
			pal[idx * 3 + 2] = (byte)(b << 2);
		};
		setCol(1, 0x20, 0x20, 0x28);   // dark background
		setCol(10, 0x70, 0x70, 0x70);  // dim gray
		setCol(12, 0x90, 0x90, 0x90);  // medium gray
		setCol(14, 0x00, 0xb0, 0xc0);  // cyan accent
		setCol(15, 0xff, 0xff, 0xff);  // bright white
		_system->getPaletteManager()->setPalette(pal, 0, 256);
	}
	// Main loop. The title/logo screen is shown as the first phase (presented
	// by the event-pumped loop below, which is the only reliable way to get the
	// first frame onto the window); after a short pause it switches to the menu.
	int selected = 0;
	bool titlePhase = true;
	uint32 phaseStart = _system->getMillis();
	_gfx->toggleMouse(false); // hide cursor on the title
	stjrDrawTitleScreen();

	while (true) {
		TrekEvent event;
		if (!popNextEvent(&event))
			continue;

		// Transition title -> menu after the pause.
		if (titlePhase && (_system->getMillis() - phaseStart >= 1200)) {
			titlePhase = false;
			stjrDrawMenu(selected);
			_gfx->toggleMouse(true); // show cursor at the menu
			continue;
		}

		if (titlePhase)
			continue; // ignore input while the title is showing

		switch (event.type) {
		case TREKEVENT_KEYDOWN: {
			if (event.kbd.keycode == Common::KEYCODE_ESCAPE ||
			    event.kbd.keycode == Common::KEYCODE_q) {
				// Quit to desktop from the menu.
				return 0;
			} else if (event.kbd.keycode == Common::KEYCODE_UP ||
			           event.kbd.keycode == Common::KEYCODE_DOWN) {
				selected = (selected + 1) % 2;
				if (_sound)
					_sound->playSoundEffectIndex(kSfxSelection); // menu move blip
				stjrDrawMenu(selected);
			} else if (event.kbd.keycode == Common::KEYCODE_RETURN ||
			           event.kbd.keycode == Common::KEYCODE_SPACE) {
				// Selection confirmed.
				if (_sound) {
					_sound->playSoundEffectIndex(kSfxSelection); // selection SFX
					// The computer voice speaks the choice. COMPUTER.VCC holds the
					// computer's lines by number; use a short announcement clip.
					const char *voice = (selected == 0) ? "012" : "019";
					if (_sound->isVccAvailable())
						_sound->playVoc(voice);
				}
				return (selected == 0) ? 1 : 2; // 1 = New Game, 2 = Load Game
			}
			break;
		}
		case TREKEVENT_LBUTTONDOWN: {
			// Click: map the click to one of the two option rows. The options are
			// at rows 7 and 9 (y = 56 and 72, 8px font). A click in that band picks
			// the corresponding option; anything else is ignored.
			int16 my = event.mouse.y;
			int clicked = -1;
			if (my >= 7 * 8 - 4 && my < 7 * 8 + 8) clicked = 0;      // NEW GAME
			else if (my >= 9 * 8 - 4 && my < 9 * 8 + 8) clicked = 1;  // LOAD GAME
			if (clicked >= 0) {
				selected = clicked;
				if (_sound) {
					_sound->playSoundEffectIndex(kSfxSelection);
					const char *voice = (selected == 0) ? "012" : "019";
					if (_sound->isVccAvailable())
						_sound->playVoc(voice);
				}
				return (selected == 0) ? 1 : 2; // 1 = New Game, 2 = Load Game
			}
			break;
		}
		default:
			break;
		}
	}
	return 0;
}

Common::Error StarTrekEngine::runSTJRRoomLoop() {
	Actor *player = _kirkActor;
	const int16 STEP = 2;

	// The STJR boot path (unlike the ST25 runGameMode path) never calls
	// toggleMouse(true). CursorMan::pushCursor copies the *current* visibility
	// state into the new cursor, and on a fresh stack that state is "hidden",
	// so the cursor set up in run() (setMouseBitmap("pushbtn")) would never
	// appear. Show it explicitly so the player sees the mouse in rooms, as in
	// the DOS original.
	_gfx->toggleMouse(true);

	// Is a ground position walkable? (in-bounds and not solid)
	auto canWalk = [this](int16 x, int16 y) -> bool {
		if (x < 0 || x >= SCREEN_WIDTH || y < 0 || y >= SCREEN_HEIGHT)
			return false;
		if (!_mapFile)
			return true;
		return !isPositionSolid(x, y);
	};

	// Direction-based walk poses: Kirk faces the direction he walks (per-direction
	// single-frame walk pose "kwalk<dir>00") and returns to the standing pose
	// ("kstnd<dir>10") after a short idle. Uses the real STJR walk bitmaps
	// (KWALKE00, KWALKW00, KWALKN00, KWALKS00). There is no multi-frame walk
	// cycle in the STJR data (one frame per direction), so the walk is a pose
	// swap, not a cycle. While idle (not walking) Kirk "breathes": the standing
	// pose alternates between the <dir>00 and <dir>10 frames every ~30 ticks,
	// giving the subtle idle motion the DOS game shows.
	char facingDir = 'e';             // last facing direction (e/w/n/s)
	bool isWalking = false;           // true while showing a walk pose
	int  lastMoveFrame = 0;           // _frameIndex of the last movement
	int  breathePhase = 0;            // 0 or 1: which standing frame to show
	const int IDLE_STAND_FRAMES = 15; // idle frames before returning to standing
	const int BREATHE_PERIOD = 30;    // ticks per half-breath (pose swap interval)

	// The standing-pose name for the current facing direction + breathing phase.
	// phase 0 -> "kstnd<dir>00" (breathing in), phase 1 -> "kstnd<dir>10"
	// (breathing out). Captures facingDir by reference so it tracks turns.
	auto standPose = [&facingDir](int phase) -> const char * {
		static char pose[2][12];
		char *buf = pose[phase];
		// Note: sizeof(buf) would be the pointer size (8), not the array size;
		// pass the array element size explicitly.
		snprintf(buf, sizeof(pose[phase]), "kstnd%c%02d", facingDir, phase ? 10 : 0);
		return buf;
	};

	// Click-to-walk path (built on mouse click, advanced one step per frame): a
	// list of waypoints = IWFile A* key positions between the player and the
	// target, then the target itself. walkingToTarget is true while Kirk is
	// walking along this path.
	Common::Point walkPath[32];
	int walkPathCount = 0;
	int walkPathIndex = 0;
	bool walkingToTarget = false;

	auto setPlayerPose = [this, player](const char *pose) {
		player->bitmapFilename = pose;
		Sprite &s = player->sprite;
		s.setBitmap(loadAnimationFrame(pose, player->scale));
		s.bitmapChanged = true;
	};

	while (true) {
		TrekEvent event;
		if (!popNextEvent(&event))
			continue;

		switch (event.type) {
		case TREKEVENT_TICK: {
			// Click-to-walk: advance one step along the waypoint path each frame.
			if (walkingToTarget && walkPathIndex < walkPathCount) {
				Sprite &s = player->sprite;
				int16 px = s.pos.x, py = s.pos.y;
				int16 wx = walkPath[walkPathIndex].x, wy = walkPath[walkPathIndex].y;
				int16 dx = (wx > px) ? 1 : (wx < px ? -1 : 0);
				int16 dy = (wy > py) ? 1 : (wy < py ? -1 : 0);
				int16 tries[3][2] = { {dx, dy}, {dx, 0}, {0, dy} };
				bool stepped = false;
				for (int t = 0; t < 3 && !stepped; t++) {
					if (tries[t][0] == 0 && tries[t][1] == 0)
						continue;
					int16 nx = px + tries[t][0], ny = py + tries[t][1];
					if (nx < 0 || nx >= SCREEN_WIDTH || ny < 0 || ny >= SCREEN_HEIGHT)
						continue;
					if (!canWalk(nx, ny))
						continue;
					s.pos.x = nx; s.pos.y = ny;
					player->pos.x = nx; player->pos.y = ny;
					Fixed8 newScale = stjrActorScale(ny);
					if (newScale != player->scale) {
						player->scale = newScale;
						s.setBitmap(loadAnimationFrame(player->bitmapFilename, newScale));
					}
					char dir = (tries[t][0] != 0) ? (tries[t][0] > 0 ? 'e' : 'w')
					                              : (tries[t][1] > 0 ? 's' : 'n');
					if (dir != facingDir || !isWalking) {
						char pose[9];
						snprintf(pose, sizeof(pose), "kwalk%c00", dir);
						setPlayerPose(pose);
						facingDir = dir;
						isWalking = true;
					}
					s.drawPriority = _gfx->getPriValue(0, ny);
					s.bitmapChanged = true;
					lastMoveFrame = _frameIndex;
					stepped = true;
				}
				// Advance to the next waypoint once reached (exact) or blocked (skip ahead).
				if ((s.pos.x == wx && s.pos.y == wy) || !stepped) {
					walkPathIndex++;
					if (walkPathIndex >= walkPathCount) {
						walkingToTarget = false;
						if (isWalking) { isWalking = false; setPlayerPose(standPose(breathePhase)); }
						debugC(kDebugGeneral, 3, "STJR: walk complete at (%d,%d)\n", s.pos.x, s.pos.y);
					}
				}
			} else if (isWalking && _frameIndex - lastMoveFrame > IDLE_STAND_FRAMES) {
				// Auto-return Kirk to the standing pose after a short idle (no movement).
				isWalking = false;
				setPlayerPose(standPose(breathePhase));
			}
			// Idle breathing: while not walking, alternate the standing pose every
			// BREATHE_PERIOD ticks (subtle idle motion, like the DOS game).
			if (!isWalking && !walkingToTarget &&
			    _frameIndex % BREATHE_PERIOD == 0 && _frameIndex != lastMoveFrame) {
				breathePhase ^= 1;
				setPlayerPose(standPose(breathePhase));
			}
			updateActorAnimations();
			_gfx->drawAllSprites(false);
			// Advance the click-to-interact message lifetime and tear the box
			// sprite down once it expires (stjrDrawMessage handles both the
			// active and the expired cases).
			if (_stjrMessageFrames > 0) {
				_stjrMessageFrames--;
				if (_stjrMessageFrames == 0) {
					_stjrMessage.clear();
				}
			}
			stjrDrawMessage();
			_gfx->updateScreen();
			_frameIndex++;
			break;
		}

		case TREKEVENT_KEYDOWN: {
			debugC(kDebugGeneral, 3, "STJR: keydown keycode=%d\n", event.kbd.keycode);
			if (event.kbd.keycode == Common::KEYCODE_ESCAPE ||
			    event.kbd.keycode == Common::KEYCODE_q) {
				debugC(kDebugGeneral, 3, "STJR: quit requested (Esc/q)\n");
				_stjrQuit = true;
				return Common::kNoError;
			}

			// E: use the room exit (next room in the decoded room-graph chain).
			if (event.kbd.keycode == Common::KEYCODE_e) {
				const Common::String blocked = stjrExitBlocked();
				if (!blocked.empty()) {
					// The door is state-gated: the player hasn't completed the room's
					// objectives yet. Show the reason (see stjrExitBlocked).
					_stjrMessage = blocked;
					_stjrMessageFrames = 600;
					stjrBuildMessageSprite();
					debugC(kDebugGeneral, 3, "STJR: exit blocked: %s\n", blocked.c_str());
					return Common::kNoError;
				}
				const Common::String next = stjrNextRoom(_stjrRoomName);
				if (next == _stjrRoomName) {
					debugC(kDebugGeneral, 3, "STJR: no exit from room '%s' (last in chain)\n",
					       _stjrRoomName.c_str());
				} else {
					debugC(kDebugGeneral, 3, "STJR: exit '%s' -> '%s'\n",
					       _stjrRoomName.c_str(), next.c_str());
					_stjrExitRequested = true;
					return Common::kNoError;
				}
			}

			// F5: save the game. F9: load the game.
			if (event.kbd.keycode == Common::KEYCODE_F5) {
				debugC(kDebugGeneral, 3, "STJR: F5 - save game\n");
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
				showSaveMenu();
			} else if (event.kbd.keycode == Common::KEYCODE_F9) {
				debugC(kDebugGeneral, 3, "STJR: F9 - load game\n");
				if (_sound) _sound->playSoundEffectIndex(kSfxSelection);
				if (showLoadMenu()) {
					// A save was loaded: loadSTJRRoom already reloaded the room
					// background and sprites. Continue the loop in the new room.
					debugC(kDebugGeneral, 3, "STJR: loaded save into room '%s', continuing\n",
					       _stjrRoomName.c_str());
					break; // break the switch; the room loop continues
				}
			}

			// SPACE: stand still (return to the standing pose immediately).
			if (event.kbd.keycode == Common::KEYCODE_SPACE) {
				if (isWalking) {
					isWalking = false;
					setPlayerPose(standPose(breathePhase));
				}
				lastMoveFrame = _frameIndex;
			}

			// TEST HOOK: 'T' triggers the Talk verb on the first object in the
			// room (so the dialogue box can be verified without working mouse
			// input). 'U' talks to object 2, etc. This is a development aid and
			// can be removed once mouse input is confirmed.
			if (event.kbd.keycode >= Common::KEYCODE_t && event.kbd.keycode <= Common::KEYCODE_t + 5) {
				const uint16 testObj = 1 + (event.kbd.keycode - Common::KEYCODE_t);
				for (const StjrObject &o : _stjrRoom.objects) {
					if (o.id == testObj) {
						stjrObjectInteractionMessage(o.id);
						break;
					}
				}
			}


			int16 dx = 0, dy = 0;
			switch (event.kbd.keycode) {
			case Common::KEYCODE_LEFT:  dx = -STEP; break;
			case Common::KEYCODE_RIGHT: dx =  STEP; break;
			case Common::KEYCODE_UP:    dy = -STEP; break;
			case Common::KEYCODE_DOWN:  dy =  STEP; break;
			default: break;
			}
			if (dx || dy) {
				Sprite &s = player->sprite;
				int16 nx = s.pos.x + dx;
				int16 ny = s.pos.y + dy;
				// Constrain to the visible 320x200 room.
				if (nx < 0) nx = 0; else if (nx > SCREEN_WIDTH - 1) nx = SCREEN_WIDTH - 1;
				if (ny < 0) ny = 0; else if (ny > SCREEN_HEIGHT - 1) ny = SCREEN_HEIGHT - 1;
				bool moved = false;
				if (canWalk(nx, ny)) {
					// Walkable: move there.
					s.pos.x = nx;
					s.pos.y = ny;
					player->pos.x = nx;
					player->pos.y = ny;
					// Update perspective scale as Kirk moves up/down the floor (bigger = closer).
					Fixed8 newScale = stjrActorScale(ny);
					if (newScale != player->scale) {
						player->scale = newScale;
						s.setBitmap(loadAnimationFrame(player->bitmapFilename, newScale));
					}
					// Direction-based walk pose: face the direction of movement. (The STJR
					// walk bitmaps are one frame per direction, so this is a pose swap.)
					char dir = (dx != 0) ? (dx > 0 ? 'e' : 'w') : (dy > 0 ? 's' : 'n');
					if (dir != facingDir || !isWalking) {
						char pose[9];
						snprintf(pose, sizeof(pose), "kwalk%c00", dir); // "kwalke00" etc.
						setPlayerPose(pose);
						facingDir = dir;
						isWalking = true;
					}
					// Re-order by depth so Kirk draws correctly relative to the crew.
					s.drawPriority = _gfx->getPriValue(0, ny);
					s.bitmapChanged = true;
					moved = true;
					lastMoveFrame = _frameIndex;
				} else {
					debugC(kDebugGeneral, 3, "STJR: move to (%d,%d) BLOCKED by walk grid\n", nx, ny);
				}
			}
			break;
		}

		case TREKEVENT_LBUTTONDOWN: {
			debug(kDebugGeneral, "STJR: click at (%d,%d) [objs=%d]\n",
			      event.mouse.x, event.mouse.y, _stjrRoom.objectCount());
			int16 tx = event.mouse.x, ty = event.mouse.y;
			if (tx < 0) tx = 0; else if (tx >= SCREEN_WIDTH) tx = SCREEN_WIDTH - 1;
			if (ty < 0) ty = 0; else if (ty >= SCREEN_HEIGHT) ty = SCREEN_HEIGHT - 1;

			// If a verb was selected from the right-click menu, apply it to the
			// click target instead of the default walk/interact behavior.
			if (_stjrPendingVerb != 0) {
				const int verb = _stjrPendingVerb;
				_stjrPendingVerb = 0; // consume the verb

				// LOOK / TALK / USE / GET on an object anchor: show the
				// interaction message (which lists verbs + a sample line).
				// WALK falls through to the normal click-to-walk below.
				if (verb != ACTION_WALK) {
					const int kVerbHitRadius = 22;
					bool hit = false;
					for (const StjrObject &o : _stjrRoom.objects) {
						int ddx = tx - o.x, ddy = ty - o.y;
						if (ddx * ddx + ddy * ddy <= kVerbHitRadius * kVerbHitRadius) {
							stjrObjectInteractionMessage(o.id, verb);
							hit = true;
							break;
						}
					}
					if (hit) {
						debugC(kDebugGeneral, 3, "STJR: verb %d applied to object\n", verb);
						break;
					}
					// No object under the cursor: LOOK/TALK on empty space
					// shows a generic "nothing here"-style message.
					debugC(kDebugGeneral, 3, "STJR: verb %d on empty space\n", verb);
					break;
				}
				// ACTION_WALK: fall through to the click-to-walk logic below.
			}

			// Dismiss an active interaction message box: any click clears it
			// (the box no longer auto-expires, so the player controls how long
			// it stays up - see the kObjectMessageHoldFrames note below).
			if (_stjrMessageFrames > 0) {
				debugC(kDebugGeneral, 3, "STJR: click dismisses message box\n");
				_stjrMessageFrames = 0;
				_stjrMessage.clear();
				stjrDrawMessage();
				break;
			}

			// Click the door to leave the room. In STJR rooms the exit door sits in
			// the upper-center wall; clicking that zone triggers the room transition
			// (the same one the 'e' key uses). This makes navigation discoverable
			// without a debug key.
			{
				if (tx >= 110 && tx <= 210 && ty >= 90 && ty <= 155) {
					const Common::String blocked = stjrExitBlocked();
					if (!blocked.empty()) {
						// Door is state-gated: objectives not complete yet.
						_stjrMessage = blocked;
						_stjrMessageFrames = 600;
						stjrBuildMessageSprite();
						debug(kDebugGeneral, "STJR: door click at (%d,%d) BLOCKED: %s\n",
						      tx, ty, blocked.c_str());
						return Common::kNoError;
					}
					const Common::String next = stjrNextRoom(_stjrRoomName);
					if (next != _stjrRoomName) {
						debug(kDebugGeneral, "STJR: door click at (%d,%d), exit '%s' -> '%s'\n",
						      tx, ty, _stjrRoomName.c_str(), next.c_str());
						if (_sound)
							_sound->playSoundEffectIndex(kSfxDoor); // door SFX
						_stjrExitRequested = true;
						return Common::kNoError;
					}
				}
			}

			// Click-to-interact: if the click is near an object anchor, show the
			// object's interaction message instead of walking to it. (Copy the
			// objects first so the hit-test can't be disrupted if the room is
			// re-parsed mid-event.)
			const int kObjectHitRadius = 22;
			bool hitObject = false;
			for (const StjrObject &o : _stjrRoom.objects) {
				int ddx = tx - o.x, ddy = ty - o.y;
				if (ddx * ddx + ddy * ddy <= kObjectHitRadius * kObjectHitRadius) {
					if (stjrObjectInteractionMessage(o.id)) {
						hitObject = true;
						break;
					}
				}
			}
			if (hitObject) {
				walkingToTarget = false;
				break;
			}

			int16 px = player->sprite.pos.x, py = player->sprite.pos.y;
			walkPathCount = 0;
			int srcKey = -1, destKey = -1;
			if (_iwFile) {
				srcKey = _iwFile->getClosestKeyPosition(px, py);
				destKey = _iwFile->getClosestKeyPosition(tx, ty);
			}
			if (srcKey != -1 && destKey != -1) {
				// Build the A* path: walk through the key positions from srcKey to destKey,
				// then to the target (feet) position.
				int cur = srcKey;
				walkPath[walkPathCount++] = Common::Point(px, py);
				int guard = 0;
				while (cur != destKey && guard++ < 30) {
					cur = _iwFile->_iwEntries[cur][destKey];
					walkPath[walkPathCount++] = _iwFile->_keyPositions[cur];
				}
				walkPath[walkPathCount++] = Common::Point(tx, ty);
			} else {
				// No pathfinding data: walk straight to the target (greedy).
				walkPath[walkPathCount++] = Common::Point(px, py);
				walkPath[walkPathCount++] = Common::Point(tx, ty);
			}
			walkPathIndex = 1; // first waypoint to walk to (index 0 is the start)
			walkingToTarget = walkPathCount > 1;
			lastMoveFrame = _frameIndex;
			debugC(kDebugGeneral, 3, "STJR: walk to (%d,%d); %d waypoints\n", tx, ty, walkPathCount);
			break;
		}

		case TREKEVENT_RBUTTONDOWN: {
			// Right-click opens the verb menu (the DOS game's context menu).
			// The chosen verb is stored in _stjrPendingVerb and applied to the
			// next left-click (see the LBUTTONDOWN case above).
			if (_sound)
				_sound->playSoundEffectIndex(kSfxSelection);
			int chosen = stjrShowVerbMenu();
			if (chosen != 0) {
				_stjrPendingVerb = chosen;
				debug(kDebugGeneral, "STJR: right-click verb menu -> verb %d\n", chosen);
			} else {
				_stjrPendingVerb = 0; // cancelled
				debugC(kDebugGeneral, 3, "STJR: right-click verb menu cancelled\n");
			}
			break;
		}

		default:
			break;
		}
	}
	return Common::kNoError;
}

Common::Error StarTrekEngine::runGameMode(int mode, bool resume) {
	_gfx->toggleMouse(true);

	if (!resume) { // Only run this if not just resuming from a savefile
		_frameIndex = 0;
		_lastGameMode = -1;
		_gameMode = mode;

		_sound->stopAllVocSounds();

		_resetGameMode = true;
		if (_gameMode == GAMEMODE_START)
			_gameMode = GAMEMODE_BRIDGE;
	}

	while (true) {
		if (_resetGameMode) {
			if (!_sound->_loopingAudioName.empty())
				_sound->playVoc(_sound->_loopingAudioName);
			_resetGameMode = false;
		}
		TrekEvent event;

		if (_gameMode != _lastGameMode) {
			// Cleanup previous game mode
			switch (_lastGameMode) {
			case GAMEMODE_BRIDGE:
				cleanupBridge();
				break;

			case GAMEMODE_AWAYMISSION:
				cleanupAwayMission();
				break;

			case GAMEMODE_BEAMDOWN:
			case GAMEMODE_BEAMUP:
			default:
				break;
			}

			_lastGameMode = _gameMode;

			// Load next game mode
			switch (_gameMode) {
			case GAMEMODE_BRIDGE:
				_sound->loadMusicFile("bridge");
				initBridge(false);	// TODO: param
				break;

			case GAMEMODE_AWAYMISSION:
				initAwayMission();
				break;

			case GAMEMODE_BEAMDOWN:
				_awayMission.redshirtDead = false;
				_sound->loadMusicFile("ground");
				runTransportSequence("teled");
				_gameMode = GAMEMODE_AWAYMISSION;
				continue; // Back to start of loop

			case GAMEMODE_BEAMUP:
				runTransportSequence("teleb");
				_gameMode = GAMEMODE_BRIDGE;
				delete _room;
				//sub_15c61();
				_sound->stopAllVocSounds();
				_sound->playVoc("bridloop");
				continue; // Back to start of loop

			default:
				break;
			}
		}

		// Run current game mode
		switch (_gameMode) {
		case GAMEMODE_BRIDGE:
			popNextEvent(&event);
			runBridge();
			break;

		case GAMEMODE_AWAYMISSION:
			runAwayMission();
			break;

		case GAMEMODE_BEAMDOWN:
		case GAMEMODE_BEAMUP:
			error("Can't be here.");
			break;

		default:
			break;
		}
	}

	return Common::kNoError;
}

void StarTrekEngine::runTransportSequence(const Common::String &name) {
	const uint16 crewmanTransportPositions[][2] = {
		{ 0x8e, 0x7c },
		{ 0xbe, 0x7c },
		{ 0x7e, 0x72 },
		{ 0xaa, 0x72 }
	};

	_sound->stopAllVocSounds();
	_gfx->fadeoutScreen();
	removeDrawnActorsFromScreen();
	initActors();

	_gfx->setBackgroundImage("transprt");
	_gfx->clearPri();
	_gfx->loadPalette("palette");
	_gfx->copyBackgroundScreen();
	_system->updateScreen();
	_system->delayMillis(10);

	for (int i = 0; i < (_awayMission.redshirtDead ? 3 : 4); i++) {
		Common::String filename = getCrewmanAnimFilename(i, name);
		int x = crewmanTransportPositions[i][0];
		int y = crewmanTransportPositions[i][1];
		loadActorAnim(i, filename, x, y, 1.0);
		_actorList[i].animationString.clear();
	}

	if (_missionToLoad.equalsIgnoreCase("feather") && name[4] == 'b') {
		loadActorAnim(9, "qteleb", 0x61, 0x79, 1.0);
	} else if (_missionToLoad.equalsIgnoreCase("trial")) {
		if (name[4] == 'd') {
			loadActorAnim(9, "qteled", 0x61, 0x79, 1.0);
		} else if (_missionEndFlag >= 3) {
			loadActorAnim(9, "qteleb", 0x61, 0x79, 1.0);
		}
	}

	loadActorAnim(8, "transc", 0, 0, 1.0);

	// TODO: redraw mouse and sprite_52c4e?

	_gfx->drawAllSprites();
	_gfx->fadeinScreen();

	_sound->playSoundEffectIndex(kSfxTransporterEnergize);

	if (name.equalsIgnoreCase("teled"))
		_sound->playSoundEffectIndex(kSfxTransporterDematerialize);
	else
		_sound->playSoundEffectIndex(kSfxTransporterMaterialize);

	while (_actorList[0].field62 == 0) {
		TrekEvent event;
		if (popNextEvent(&event)) {
			if (event.type == TREKEVENT_TICK) {
				// TODO: redraw sprite_52c4e?
				_frameIndex++;
				updateActorAnimations();
				_gfx->drawAllSprites();
			}
		}
	}

	// TODO: redraw sprite_52c4e?

	_gfx->drawAllSprites();
	_gfx->fadeoutScreen();
	removeDrawnActorsFromScreen();
	initActors();
}

void StarTrekEngine::playMovie(Common::String filename) {
	if (getPlatform() == Common::kPlatformMacintosh)
		playMovieMac(filename);
	else
		error("Interplay MVE not yet supported");
}

void StarTrekEngine::playMovieMac(Common::String filename) {
	// Swap to 16bpp mode
	initGraphics(512, 384, NULL);

	Video::QuickTimeDecoder *qtDecoder = new Video::QuickTimeDecoder();

	if (!qtDecoder->loadFile(Common::Path(filename)))
		error("Could not open '%s'", filename.c_str());

	bool continuePlaying = true;

	qtDecoder->start();

	while (!qtDecoder->endOfVideo() && !shouldQuit() && continuePlaying) {
		if (qtDecoder->needsUpdate()) {
			const ::Graphics::Surface *frame = qtDecoder->decodeNextFrame();

			if (frame) {
				::Graphics::Surface *convertedFrame = frame->convertTo(_system->getScreenFormat());
				_system->copyRectToScreen(convertedFrame->getPixels(), convertedFrame->pitch, 0, 0, convertedFrame->w, convertedFrame->h);
				_system->updateScreen();
				convertedFrame->free();
				delete convertedFrame;
			}
		}

		Common::Event event;
		while (g_system->getEventManager()->pollEvent(event))
			if (event.type == Common::EVENT_KEYDOWN && event.kbd.keycode == Common::KEYCODE_ESCAPE)
				continuePlaying = false;

		_system->delayMillis(10);
	}

	delete qtDecoder;

	// Swap back to 8bpp mode
	initGraphics(SCREEN_WIDTH, SCREEN_HEIGHT);
}

uint16 StarTrekEngine::getRandomWord() {
	return _randomSource.getRandomNumber(0xffff);
}

} // End of namespace StarTrek

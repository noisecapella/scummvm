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

#include "startrek/resource.h"
#include "startrek/sound.h"
#include "startrek/vccsoundbank.h"

#include "common/file.h"
#include "common/macresman.h"
#include "common/tokenizer.h"

#include "audio/audiostream.h"
#include "audio/decoders/raw.h"
#include "audio/decoders/voc.h"
#include "audio/mods/protracker.h"

namespace StarTrek {

// Main Sound Functions

Sound::Sound(StarTrekEngine *vm) : _vm(vm) {
	_midiDevice = MT_AUTO;
	_midiDriver = nullptr;
	_loopingMidiTrack = MIDITRACK_0;

	if (_vm->getPlatform() == Common::kPlatformDOS) {
		_midiDevice = MidiDriver::detectDevice(MDT_PCSPK | MDT_ADLIB | MDT_MIDI | MDT_PREFER_MT32);
		_midiDriver = MidiDriver::createMidi(_midiDevice);
		_midiDriver->open();

		for (int i = 0; i < NUM_MIDI_SLOTS; i++) {
			_midiSlots[i].slot = i;
			_midiSlots[i].track = -1;

			// The main PC versions use XMIDI. ST25 Demo and Macintosh versions use SMF.
			if ((_vm->getGameType() == GType_ST25 && _vm->getFeatures() & GF_DEMO) || _vm->getPlatform() == Common::kPlatformMacintosh)
				_midiSlots[i].midiParser = MidiParser::createParser_SMF();
			else
				_midiSlots[i].midiParser = MidiParser::createParser_XMIDI();

			_midiSlots[i].midiParser->setMidiDriver(_midiDriver);
			_midiSlots[i].midiParser->setTimerRate(_midiDriver->getBaseTempo());
		}

		_midiDriver->setTimerCallback(this, Sound::midiDriverCallback);
	} else {
		_vm->_musicWorking = false;
	}

	_soundHandle = new Audio::SoundHandle();
	_ambiencePlaying = false;
	_loadedSoundData = nullptr;
	_loadedSoundDataSize = 0;

	for (int i = 1; i < NUM_MIDI_SLOTS; i++) {
		_midiSlotList.push_back(&_midiSlots[i]);
	}

	// STJR voices/sfx live in ACMP-compressed .VCC containers. Index them if
	// present; they let us play audio even without the classic voc/ dump.
	_vccBank = new VccSoundBank();
	_vccAvailable = _vccBank->init() > 0;
	if (_vccAvailable)
		debug("VccSoundBank: %d ACMP clips available", _vccBank->clipCount());

	if (!(_vm->getFeatures() & GF_CDROM))
		_vm->_sfxWorking = false;
	else if (!SearchMan.hasFile("voc/speech.mrk") && !_vccAvailable) {
		warning("Couldn't find 'voc/speech.mrk' or any .VCC files. The 'trekcd/voc/' directory or the VCC containers should be available. Continuing without CD audio");
		_vm->_sfxWorking = false;
	}

	_playingSpeech = false;
}

Sound::~Sound() {
	// Teardown order matters here. The ADLlib OPL is driven from the mixer's
	// audio thread, which calls midiDriverCallback() -> midiParser->onTimer().
	// MixerImpl::stopHandle() (called via _midiDriver->close() -> OPL::stop())
	// deletes the OPL channel while holding the mixer mutex; mixCallback() holds
	// that same mutex for its whole run (including the onTimer() call). So by the
	// time close() returns, no onTimer() can be in flight on the audio thread.
	// Deleting the parsers *first* (the old order) let the audio thread dereference
	// a freed midiParser during quit (Escape) -> segfault. Close the driver first.
	if (_midiDriver) {
		_midiDriver->setTimerCallback(nullptr, nullptr);
		_midiDriver->close();
	}
	for (int i = 0; i < NUM_MIDI_SLOTS; i++) {
		delete _midiSlots[i].midiParser;
		_midiSlots[i].midiParser = nullptr;
	}
	delete _midiDriver;
	delete _soundHandle;
	delete[] _loadedSoundData;
	delete _vccBank;
}


void Sound::clearAllMidiSlots() {
	for (int i = 0; i < NUM_MIDI_SLOTS; i++) {
		clearMidiSlot(i);
	}
}

void Sound::playMidiTrack(MidiTracks track) {
	if (!_vm->_musicEnabled || !_vm->_musicWorking)
		return;

	// TODO: Demo music
	if (_vm->getFeatures() & GF_DEMO)
		return;

	assert(_loadedSoundData != nullptr);

	// Check if a midi slot for this track exists already
	for (int i = 1; i < NUM_MIDI_SLOTS; i++) {
		if (_midiSlots[i].track == track) {
			debugC(6, kDebugSound, "Playing MIDI track %d (slot %d)", track, i);
			_midiSlots[i].midiParser->loadMusic(_loadedSoundData, _loadedSoundDataSize);
			_midiSlots[i].midiParser->setTrack(track);

			// Shift this to the back (most recently used)
			_midiSlotList.remove(&_midiSlots[i]);
			_midiSlotList.push_back(&_midiSlots[i]);
			return;
		}
	}

	// Take the least recently used slot and use that for the sound effect
	MidiPlaybackSlot *slot = _midiSlotList.front();
	_midiSlotList.pop_front();
	_midiSlotList.push_back(slot);
	playMidiTrackInSlot(slot->slot, track);
}

void Sound::playMidiTrackInSlot(int slot, MidiTracks track) {
	assert(_loadedSoundData != nullptr);
	debugC(6, kDebugSound, "Playing MIDI track %d (slot %d)", track, slot);

	clearMidiSlot(slot);

	if (track != -1) {
		_midiSlots[slot].track = track;
		_midiSlots[slot].midiParser->loadMusic(_loadedSoundData, _loadedSoundDataSize);
		_midiSlots[slot].midiParser->setTrack(track);
	}
}

bool Sound::isMidiPlaying() {
	if (!_vm->_musicWorking)
		return false;

	for (int i = 0; i < NUM_MIDI_SLOTS; i++) {
		if (_midiSlots[i].midiParser->isPlaying())
			return true;
	}

	return false;
}

void Sound::loadMusicFile(const Common::String &baseSoundName) {
	bool isDemo = _vm->getFeatures() & GF_DEMO;

	clearAllMidiSlots();

	if (baseSoundName == _loadedMidiFilename)
		return;

	_loadedMidiFilename = baseSoundName;

	if (_vm->getPlatform() == Common::kPlatformDOS && !isDemo) {
		loadPCMusicFile(baseSoundName);
	} else if (_vm->getPlatform() == Common::kPlatformDOS && isDemo) {
		//playSMFSound(baseSoundName);
	} else if (_vm->getPlatform() == Common::kPlatformAmiga) {
		//playAmigaSound(baseSoundName);
	} else if (_vm->getPlatform() == Common::kPlatformMacintosh) {
		//playMacSMFSound(baseSoundName);
	}
}

void Sound::playMidiMusicTracks(MidiTracks startTrack, MidiLoopType loopType) {
	if (!_vm->_musicWorking || !_vm->_musicEnabled)
		return;

	if (loopType == kLoopTypeRepeat)
		_loopingMidiTrack = startTrack;
	else if (loopType == kLoopTypeNone)
		_loopingMidiTrack = MIDITRACK_NONE;

	if (_vm->_musicEnabled)
		playMidiTrackInSlot(0, startTrack);
}

/**
 * TODO: original game had some caching of loaded voc files.
 */
void Sound::playVoc(const Common::String &baseSoundName) {
	/*
	if (_vm->getPlatform() == Common::kPlatformAmiga)
		playAmigaSoundEffect(baseSoundName);
	else if (_vm->getPlatform() == Common::kPlatformMacintosh)
		playMacSoundEffect(baseSoundName);
	else
	*/
	bool loop = false;
	if (baseSoundName.size() == 8 && baseSoundName.hasSuffixIgnoreCase("loop")) {
		_loopingAudioName = baseSoundName;
		loop = true;
	}

	if (!_vm->_sfxEnabled || !_vm->_sfxWorking)
		return;

	/*
	// This is probably just driver initialization stuff...
	if (word_5113a == 0)
		sub_2aaa3();
	*/

	// Prefer the classic voc/ dump if present; otherwise fall back to the ACMP
	// .VCC bank (STJR). This lets sound effects play from the CD image alone.
	Common::Path soundName = Common::Path("voc/sfx/").appendComponent(baseSoundName + ".voc");
	Common::SeekableReadStream *readStream = SearchMan.createReadStreamForMember(soundName);

	for (int i = 0; i < MAX_SFX_PLAYING; i++) {
		if (_vm->_system->getMixer()->isSoundHandleActive(_sfxHandles[i]))
			continue;

		Audio::AudioStream *audioStream = nullptr;

		if (readStream != nullptr) {
			debugC(5, kDebugSound, "Playing sound effect '%s'", soundName.toString().c_str());
			Audio::RewindableAudioStream *srcStream = Audio::makeVOCStream(readStream, Audio::FLAG_UNSIGNED, DisposeAfterUse::YES);
			if (loop)
				audioStream = new Audio::LoopingAudioStream(srcStream, 0, DisposeAfterUse::YES);
			else
				audioStream = srcStream;
		} else if (_vccAvailable && _vccBank->hasClip(baseSoundName)) {
			debugC(5, kDebugSound, "Playing VCC sound effect '%s'", baseSoundName.c_str());
			audioStream = _vccBank->makeStream(baseSoundName);
		}

		if (audioStream == nullptr) {
			debugC(3, kDebugSound, "No source for sound effect '%s'", baseSoundName.c_str());
			delete readStream;
			continue;
		}

		delete readStream;
		_vm->_system->getMixer()->playStream(Audio::Mixer::kSFXSoundType, &_sfxHandles[i], audioStream);
		return;
	}

	delete readStream;
	debugC(3, kDebugSound, "No sound slot to play '%s'", baseSoundName.c_str());
}

void Sound::playSpeech(const Common::String &basename) {
	stopPlayingSpeech();

	Audio::QueuingAudioStream *audioQueue = nullptr;
	Common::StringTokenizer tok(basename, ",");

	// Play a list of comma-separated audio files in sequence (usually there's only one)
	while (!tok.empty()) {
		Common::Path filename = Common::Path("voc/").append(Common::Path(tok.nextToken() + ".voc", '\\'));
		debugC(5, kDebugSound, "Playing speech '%s'", filename.toString().c_str());
		Common::SeekableReadStream *readStream = SearchMan.createReadStreamForMember(filename);
		Audio::AudioStream *audioStream = nullptr;
		if (readStream != nullptr) {
			debugC(5, kDebugSound, "Playing speech '%s'", filename.toString().c_str());
			audioStream = Audio::makeVOCStream(readStream, Audio::FLAG_UNSIGNED, DisposeAfterUse::YES);
			delete readStream;
		} else if (_vccAvailable && _vccBank->hasClip(basename)) {
			debugC(5, kDebugSound, "Playing VCC speech '%s'", basename.c_str());
			audioStream = _vccBank->makeStream(basename);
		}

		if (audioStream != nullptr) {
			if (audioQueue == nullptr)
				audioQueue = Audio::makeQueuingAudioStream(audioStream->getRate(), audioStream->isStereo());
			audioQueue->queueAudioStream(audioStream, DisposeAfterUse::YES);
		}
	}

	if (audioQueue != nullptr) {
		audioQueue->finish();
		_vm->_system->getMixer()->playStream(Audio::Mixer::kSpeechSoundType, &_speechHandle, audioQueue);
		_playingSpeech = true;
	}
}

void Sound::stopAllVocSounds() {
	stopPlayingSpeech();

	for (int i = 0; i < MAX_SFX_PLAYING; i++) {
		_vm->_system->getMixer()->stopHandle(_sfxHandles[i]);
	}
}

void Sound::stopPlayingSpeech() {
	if (_playingSpeech) {
		debugC(5, kDebugSound, "Canceled speech playback");
		_playingSpeech = false;
		_vm->_system->getMixer()->stopHandle(_speechHandle);
	}
}

void Sound::playSoundEffectIndex(SoundEffects index) {
	if (!(_vm->getFeatures() & GF_CDROM))
		playMidiTrack((MidiTracks)index);
	else {
		switch (index) {
		case kSfxTricorder:
			playVoc("tricorde");
			break;
		case kSfxDoor:
			playVoc("STDOOR1");
			break;
		case kSfxPhaser:
			playVoc("ENTPHASR");
			break;
		case kSfxButton:
			// STJR has no MIDI SFX data (playMidiTrack would assert); use the VCC
			// beep clip instead. playVoc falls back to the VCC bank.
			playVoc("FBEEPS");
			break;
		case kSfxTransporterDematerialize:
			playVoc("TRANSDEM");
			break;
		case kSfxTransporterMaterialize:
			playVoc("TRANSMAT");
			break;
		case kSfxTransporterEnergize:
			playVoc("TRANSENE");
			break;
		case kSfxSelection:
			// Menu navigation/selection blip. STJR has no MIDI SFX data, so use
			// the VCC beep clip (playVoc falls back to the VCC bank).
			playVoc("FBEEPS");
			break;
		case kSfxHailing:
			playVoc("HAILING");
			break;
		case kSfxPhaser2:
			playVoc("SCOTPHAS");
			break;
		case kSfxPhotonTorpedoes:
			playVoc("SCOTTORP");
			break;
		case kSfxShieldHit:
			playVoc("HITSHIEL");
			break;
		case kSfxUnk:
			playMidiTrack(MIDITRACK_SFX_UNK);
			break;
		case kSfxRedAlert:
			playVoc("REDALERT");
			break;
		case kSfxWarp:
			playVoc("WARP1");
			break;
		default:
			debugC(kDebugSound, 6, "Unmapped sound 0x%x", index);
			break;
		}
	}
}

void Sound::toggleMusic() {
	setMusicEnabled(!_vm->_musicEnabled);
}

void Sound::setMusicEnabled(bool enable) {
	if (!_vm->_musicWorking || _vm->_musicEnabled == enable)
		return;

	_vm->_musicEnabled = enable;

	if (enable)
		playMidiTrackInSlot(0, _loopingMidiTrack);
	else
		clearMidiSlot(0);
}

void Sound::toggleSfx() {
	setSfxEnabled(!_vm->_sfxEnabled);
}

void Sound::setSfxEnabled(bool enable) {
	if (!_vm->_sfxWorking || _vm->_sfxEnabled == enable)
		return;

	_vm->_sfxEnabled = enable;

	if (!enable) {
		for (int i = 1; i < NUM_MIDI_SLOTS; i++)
			clearMidiSlot(i);
	}

	if (!enable) {
		stopAllVocSounds();
	} else if (!_loopingAudioName.empty()) {
		playVoc(_loopingAudioName);
	}
}

void Sound::checkLoopMusic() {
	// TODO
	// It might be better to get rid of this altogether and deal with it in callbacks...
}

// Map a STJR room name (e.g. "noman0", "fed10") to its BACKSND.VCC ambience
// clip. The clips are named <EP><room><suffix>, e.g. NOMA0NRM (noman0 "normal"),
// NOMA2 (noman2), FED00 (fed0). Returns an empty string if the room has no known
// ambience (the caller then plays nothing rather than the wrong loop).
static Common::String stjrRoomAmbienceClip(const Common::String &roomName) {
	Common::String r = roomName;
	r.toLowercase();

	// NOMAN (Gothos) episode
	if (r == "noman0")   return "NOMA0NRM";
	if (r == "noman2")   return "NOMA2";
	if (r == "noman10")  return "NOMA10NV";

	// FED (Enterprise/station) episode
	if (r == "fed0")     return "FED00";
	if (r == "fed2")     return "FED02";
	if (r == "fed4")     return "FED4V2";
	if (r == "fed10")    return "FED10";
	if (r == "fed12")    return "FED12";
	if (r == "fed3c")    return "FED3";

	// LIGHT episode
	if (r == "light0")   return "LIGHT1";

	// MADNESS episode
	if (r == "madness0") return "MAD0";

	// METH episode
	if (r == "meth0")    return "METH0";

	// SENTINEL episode
	if (r == "sentnl0")  return "SENT0V2";

	// VOIDS episode
	if (r == "voids0")   return "VOIDS0";
	if (r == "voids2")   return "VOIDS2";
	if (r == "voids10")  return "VOIDS10";

	// SCOTTY episode (no dedicated ambience clips found; fall back to none)

	return "";
}

void Sound::playRoomAmbience(const Common::String &roomName) {
	// Stop any previous ambience first.
	stopRoomAmbience();

	if (!_vm->_sfxEnabled || !_vm->_sfxWorking)
		return;
	if (!(_vm->getFeatures() & GF_CDROM))
		return;
	if (!_vccAvailable)
		return;

	Common::String clip = stjrRoomAmbienceClip(roomName);
	if (clip.empty() || !_vccBank->hasClip(clip)) {
		debugC(3, kDebugSound, "No room ambience for '%s'", roomName.c_str());
		return;
	}

	debugC(4, kDebugSound, "Playing room ambience '%s' for '%s'", clip.c_str(), roomName.c_str());

	Audio::RewindableAudioStream *stream = _vccBank->makeStream(clip);
	if (!stream) {
		debugC(3, kDebugSound, "Failed to decode ambience clip '%s'", clip.c_str());
		return;
	}

	// Loop the ambience indefinitely (the original loops room background sounds).
	Audio::AudioStream *looping = new Audio::LoopingAudioStream(stream, 0, DisposeAfterUse::YES);
	_vm->_system->getMixer()->playStream(Audio::Mixer::kSFXSoundType, &_ambienceHandle, looping);
	_ambiencePlaying = true;
}

void Sound::stopRoomAmbience() {
	if (_ambiencePlaying) {
		_vm->_system->getMixer()->stopHandle(_ambienceHandle);
		_ambiencePlaying = false;
	}
}

void Sound::playSTJRMusic(const Common::String &base) {
	// Stop any current STJR music.
	clearAllMidiSlots();
	if (base.empty())
		return;

	// loadPCMusicFile loads the .AD (XMI) file into _loadedSoundData for the
	// ADLIB/OPL device (the default). It is a no-op if the file is missing.
	loadMusicFile(base);

	if (!_loadedSoundData || _loadedSoundDataSize == 0) {
		debugC(3, kDebugSound, "STJR music '%s.AD' not found", base.c_str());
		return;
	}
	// Play track 0, looping (the original loops the room/bridge music).
	playMidiMusicTracks(MIDITRACK_0, kLoopTypeRepeat);
	debugC(4, kDebugSound, "STJR: playing background music '%s' (loop, %d bytes)", base.c_str(), (int)_loadedSoundDataSize);
}


// XMIDI or SM sound
void Sound::loadPCMusicFile(const Common::String &baseSoundName) {
	Common::String soundName = baseSoundName;

	soundName += '.';

	switch (MidiDriver::getMusicType(_midiDevice)) {
	case MT_MT32:
		if (_vm->getFeatures() & GF_DEMO)
			soundName += "ROL";
		else
			soundName += "MT";
		break;
	case MT_PCSPK:
		if (_vm->getFeatures() & GF_DEMO)
			return; // Not supported...
		else
			soundName += "PC";
		break;
	default:
		if (_vm->getFeatures() & GF_DEMO)
			soundName += "ADL";
		else
			soundName += "AD";
		break;
	}

	debugC(5, kDebugSound, "Loading midi \'%s\'\n", soundName.c_str());
	Common::MemoryReadStreamEndian *soundStream = _vm->_resource->loadFile(soundName.c_str());

	if (_loadedSoundData != nullptr)
		delete[] _loadedSoundData;
	_loadedSoundDataSize = soundStream->size();
	_loadedSoundData = new byte[_loadedSoundDataSize];
	soundStream->read(_loadedSoundData, _loadedSoundDataSize);

	// FIXME: should music start playing when this is called?
	//_midiSlots[0].midiParser->loadMusic(_loadedSoundData, soundStream->size());

	delete soundStream;
}

void Sound::clearMidiSlot(int slot) {
	if (!_vm->_musicWorking)
		return;

	_midiSlots[slot].midiParser->stopPlaying();
	_midiSlots[slot].midiParser->unloadMusic();
	_midiSlots[slot].track = -1;
}

// Static callback method
void Sound::midiDriverCallback(void *data) {
	Sound *s = (Sound *)data;
	for (int i = 0; i < NUM_MIDI_SLOTS; i++) {
		// Guard against the parser being torn down during shutdown. The driver
		// is closed before the parsers are deleted (see ~Sound), but this makes
		// the callback robust if the timer ever fires in a teardown window.
		if (s->_midiSlots[i].midiParser)
			s->_midiSlots[i].midiParser->onTimer();
	}

	// TODO: put this somewhere other than the midi callback...
	if (s->_playingSpeech && !s->_vm->_system->getMixer()->isSoundHandleActive(s->_speechHandle)) {
		s->stopPlayingSpeech();
		s->_vm->_finishedPlayingSpeech = true;
	}
}

} // End of namespace StarTrek

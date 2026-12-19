// stjr86pit.cpp — 8253/8254 PIT, transcribed from the oracle's hardware/timer.cpp
// (DOSBox 0.74-3) and retimed onto an explicit host-millisecond clock.
//
// The oracle schedules counter 0's IRQ0 through the DOSBox PIC event queue
// (PIC_AddEvent / PIT0_Event) and derives every counter value from
// (PIC_FullIndex() - start).  include/pic.h documents PIC_AddEvent's delay as
// "Delay in milliseconds" and PIC_FullIndex() = PIC_Ticks + PIC_TickIndex() is in the
// same millisecond units (the counter_latch formula cntr - index*(RATE/1000) is only
// dimensionally correct in ms), so this model uses the host-supplied `nowMs` in place
// of PIC_FullIndex() and an explicit next-IRQ0 deadline in place of the event queue.
// Every formula below is the oracle's, verbatim.
#include "stjr86pit.h"
#include <cmath>

namespace Startrek {

static inline uint16_t bin2bcd(uint16_t val) {
	return (uint16_t)((val % 10) + (((val / 10) % 10) << 4) + (((val / 100) % 10) << 8) + (((val / 1000) % 10) << 12));
}
static inline uint16_t bcd2bin(uint16_t val) {
	return (uint16_t)((val & 0x0f) + ((val >> 4) & 0x0f) * 10 + ((val >> 8) & 0x0f) * 100 + ((val >> 12) & 0x0f) * 1000);
}

// TIMER() constructor initial state (timer.cpp TIMER::TIMER).
void StjrPit::reset() {
	ctr[0] = Counter{}; ctr[1] = Counter{}; ctr[2] = Counter{};
	ctr[0].cntr = 0x10000; ctr[0].writeState = 3; ctr[0].readState = 3;
	ctr[0].readLatch = 0; ctr[0].writeLatch = 0; ctr[0].mode = 3; ctr[0].bcd = false;
	ctr[0].goReadLatch = true; ctr[0].counterStatusSet = false; ctr[0].updateCount = false;

	ctr[1].bcd = false; ctr[1].writeState = 1; ctr[1].readState = 1; ctr[1].goReadLatch = true;
	ctr[1].cntr = 18; ctr[1].mode = 2; ctr[1].writeState = 3; ctr[1].counterStatusSet = false;

	ctr[2].readLatch = 1320; ctr[2].writeState = 3; ctr[2].readState = 3; ctr[2].mode = 3;
	ctr[2].bcd = false; ctr[2].cntr = 1320; ctr[2].goReadLatch = true; ctr[2].counterStatusSet = false;
	ctr[2].counting = false;

	for (int i = 0; i < 3; i++)
		ctr[i].delay = 1000.0 / (PIT_TICK_RATE / (double)ctr[i].cntr);

	nowMs = 0.0; gate2 = false; irq0Pending = false; irq0Count = 0;
	latchedStatus = false; latchedStatusVal = 0; latchedStatusLocked = false;
	// TIMER ctor: PIC_AddEvent(PIT0_Event, pit[0].delay) -> first IRQ0 one period out.
	irq0Scheduled = true; nextIrq0Ms = ctr[0].delay;
}

// counter_output() (timer.cpp): the OUT pin level of `counter`.
bool StjrPit::counterOutputRaw(int counter) const {
	const Counter &p = ctr[counter];
	double index = nowMs - p.startMs;
	if (p.delay <= 0.0) return true;
	switch (p.mode) {
	case 0: if (p.newMode) return false;            return index > p.delay;
	case 2: if (p.newMode) return true;  index = std::fmod(index, p.delay); return index > 0;
	case 3: if (p.newMode) return true;  index = std::fmod(index, p.delay); return index * 2 < p.delay;
	case 4: return true;                            // "always high" (Space Marines quirk)
	default: return true;
	}
}
bool StjrPit::counterOutput(int counter) { return counterOutputRaw(counter); }

// counter_latch() (timer.cpp): fill readLatch with the present count.
void StjrPit::counterLatch(int counter) {
	Counter &p = ctr[counter];
	p.goReadLatch = false;
	if (counter == 2 && !gate2 && p.mode != 1) return;   // gate2 disabled: don't update

	double index = nowMs - p.startMs;
	const double rateKHz = PIT_TICK_RATE / 1000.0;
	switch (p.mode) {
	case 4:
	case 0:   // interrupt on terminal count; counter keeps counting past terminal count
		if (index > p.delay) {
			index -= p.delay;
			if (p.bcd) { index = std::fmod(index, (1000.0 / PIT_TICK_RATE) * 10000.0); p.readLatch = (uint16_t)(9999  - index * rateKHz); }
			else       { index = std::fmod(index, (1000.0 / PIT_TICK_RATE) * 0x10000); p.readLatch = (uint16_t)(0xffff - index * rateKHz); }
		} else {
			p.readLatch = (uint16_t)(p.cntr - index * rateKHz);
		}
		break;
	case 1:   // one-shot / retriggerable
		if (p.counting) {
			if (index > p.delay) p.readLatch = 0xffff;
			else p.readLatch = (uint16_t)(p.cntr - index * rateKHz);
		}
		break;
	case 2:   // rate generator
		index = std::fmod(index, p.delay);
		p.readLatch = (uint16_t)(p.cntr - (index / p.delay) * p.cntr);
		break;
	case 3:   // square wave
		index = std::fmod(index, p.delay);
		index *= 2;
		if (index > p.delay) index -= p.delay;
		p.readLatch = (uint16_t)(p.cntr - (index / p.delay) * p.cntr);
		p.readLatch &= 0xfffe;   // mode 3 never returns an odd LSB (Corncob 3D fix)
		break;
	default:
		p.readLatch = 0xffff;
		break;
	}
}

uint16_t StjrPit::currentCount(int counter) {
	Counter &p = ctr[counter];
	bool had = p.goReadLatch;
	counterLatch(counter);
	if (!had) { /* oracle only latches when go_read_latch; mirror the value anyway */ }
	return p.readLatch;
}

// write_latch() (timer.cpp): a write to counter port 0x40/0x42.
void StjrPit::writeLatch(int counter, uint8_t val) {
	Counter &p = ctr[counter];
	if (p.bcd) p.writeLatch = bin2bcd(p.writeLatch);
	switch (p.writeState) {
	case 0: p.writeLatch = (uint16_t)(p.writeLatch | ((val & 0xff) << 8)); p.writeState = 3; break;
	case 3: p.writeLatch = val & 0xff;                                     p.writeState = 0; break;
	case 1: p.writeLatch = val & 0xff;                                     break;
	case 2: p.writeLatch = (uint16_t)((val & 0xff) << 8);                  break;
	}
	if (p.bcd) p.writeLatch = bcd2bin(p.writeLatch);
	if (p.writeState != 0) {                       // a complete count has been assembled
		if (p.writeLatch == 0) p.cntr = p.bcd ? 9999 : 0x10000;
		else                   p.cntr = p.writeLatch;

		if (!p.newMode && p.mode == 2 && counter == 0) {
			// mode 2: a new count takes effect only when the old one runs out
			p.updateCount = true;
			return;
		}
		p.startMs = nowMs;
		p.delay = 1000.0 / (PIT_TICK_RATE / (double)p.cntr);

		if (counter == 0) {
			if (p.newMode || p.mode == 0) {
				if (p.mode == 0) irq0Scheduled = false;   // PIC_RemoveEvents(PIT0_Event)
				scheduleIrq0();                           // PIC_AddEvent(PIT0_Event, delay)
			}
		}
		// counter 2 -> PCSPEAKER_SetCounter (speaker gate handled via setGate2/port 0x61)
		p.newMode = false;
	}
}

// read_latch() (timer.cpp): a read from counter port 0x40/0x41/0x42.
uint8_t StjrPit::readLatch(int counter) {
	Counter &p = ctr[counter];
	uint8_t ret = 0;
	if (p.counterStatusSet) {                 // a status word was latched: read it first
		p.counterStatusSet = false;
		latchedStatusLocked = false;
		ret = latchedStatusVal;
		return ret;
	}
	if (p.goReadLatch) counterLatch(counter);
	uint16_t v = p.readLatch;
	if (p.bcd) v = bin2bcd(v);
	switch (p.readState) {
	case 0: ret = (v >> 8) & 0xff; p.readState = 3; p.goReadLatch = true; break;  // MSB, then LSB
	case 3: ret = v & 0xff;        p.readState = 0; break;                       // LSB, then MSB
	case 1: ret = v & 0xff;        p.goReadLatch = true; break;                  // LSB only
	case 2: ret = (v >> 8) & 0xff; p.goReadLatch = true; break;                  // MSB only
	default: ret = 0; break;
	}
	if (p.bcd) p.readLatch = bcd2bin(v);
	return ret;
}

// status_latch() (timer.cpp): build the read-back status word for `counter`.
static uint8_t pitStatus(const StjrPit::Counter &p, bool out) {
	uint8_t s = 0;
	if (p.bcd) s |= 0x1;
	s |= (uint8_t)((p.mode & 7) << 1);
	if (p.readState == 0 || p.readState == 3) s |= 0x30;
	else if (p.readState == 1) s |= 0x10;
	else if (p.readState == 2) s |= 0x20;
	if (out) s |= 0x80;
	if (p.newMode) s |= 0x40;            // bit 6: counter value not yet loaded
	return s;
}

// write_p43() (timer.cpp): the control word / latch command.
void StjrPit::writeP43(uint8_t val) {
	uint8_t latch = (val >> 6) & 0x03;
	switch (latch) {
	case 0: case 1: case 2: {
		if ((val & 0x30) == 0) {                 // counter latch command: latch count ONLY
			counterLatch(latch);
		} else {
			Counter &p = ctr[latch];
			p.bcd = (val & 1) > 0;
			if (val & 1) { if (p.cntr >= 9999) p.cntr = 9999; }
			if (p.counterStatusSet) { p.counterStatusSet = false; latchedStatusLocked = false; }
			p.updateCount = false;
			p.counting = false;
			p.readState  = (val >> 4) & 0x03;
			p.writeState = (val >> 4) & 0x03;
			uint8_t mode = (val >> 1) & 0x07;
			if (mode > 5) mode -= 4;             // 6,7 behave as 2,3
			if (!p.mode) p.mode = mode;          // "don't set directly" quirk, then set below
			if (latch == 0) {
				irq0Scheduled = false;           // PIC_RemoveEvents(PIT0_Event)
				if (!counterOutputRaw(0) && mode) {
					irq0Pending = true;          // PIC_ActivateIRQ(0): OUT low + mode!=0
					irq0Count++;
				}
				if (!mode) irq0Pending = false;  // PIC_DeActivateIRQ(0)
			}
			p.newMode = true;
			p.mode = mode;
		}
		break;
	}
	case 3: {
		if ((val & 0x20) == 0) {                 // latch multiple counters
			if (val & 0x02) counterLatch(0);
			if (val & 0x04) counterLatch(1);
			if (val & 0x08) counterLatch(2);
		}
		if ((val & 0x10) == 0) {                 // latch status word(s)
			if (!latchedStatusLocked) {
				int which = (val & 0x02) ? 0 : (val & 0x04) ? 1 : (val & 0x08) ? 2 : -1;
				if (which >= 0) {
					latchedStatusVal = pitStatus(ctr[which], counterOutputRaw(which));
					latchedStatus = true;
					ctr[which].counterStatusSet = true;
					latchedStatusLocked = true;
				}
			}
		}
		break;
	}
	}
}

// TIMER_SetGate2() (timer.cpp): counter 2 gate from the speaker data bit.
void StjrPit::setGate2(bool in) {
	if (gate2 == in) return;
	Counter &p = ctr[2];
	switch (p.mode) {
	case 0:
		if (in) p.startMs = nowMs;
		else { counterLatch(2); p.cntr = p.readLatch; }
		break;
	case 1:
		if (in) { p.counting = true; p.startMs = nowMs; }
		break;
	case 2:
	case 3:
		if (in) p.startMs = nowMs;
		else counterLatch(2);
		break;
	default: break;                              // modes 4/5 unsupported gate
	}
	gate2 = in;
}

// Arm counter 0's rate-generator IRQ0 one period out (PIC_AddEvent(PIT0_Event, delay)).
void StjrPit::scheduleIrq0() {
	irq0Scheduled = true;
	nextIrq0Ms = nowMs + ctr[0].delay;
}

// Advance the emulated clock by `ms` and fire any due counter-0 IRQ0 (PIT0_Event).
void StjrPit::tick(double ms) {
	if (ms <= 0.0) return;
	nowMs += ms;
	// Counter 0 rate generator: one IRQ0 per elapsed period while mode != 0.
	if (irq0Scheduled && ctr[0].mode != 0) {
		while (nowMs >= nextIrq0Ms) {
			irq0Pending = true;
			irq0Count++;
			ctr[0].startMs += ctr[0].delay;        // PIT0_Event: start += delay
			if (ctr[0].updateCount) {
				ctr[0].delay = 1000.0 / (PIT_TICK_RATE / (double)ctr[0].cntr);
				ctr[0].updateCount = false;
			}
			nextIrq0Ms += ctr[0].delay;            // PIC_AddEvent(PIT0_Event, delay)
		}
	}
}

bool StjrPit::drainIrq0() {
	if (!irq0Pending) return false;
	irq0Pending = false;
	return true;
}

uint8_t StjrPit::read(uint16_t port) {
	switch (port & 0xff) {
	case 0x40: return readLatch(0);
	case 0x41: return readLatch(1);
	case 0x42: return readLatch(2);
	default:   return 0xff;                        // 0x43 has no read handler
	}
}

void StjrPit::write(uint16_t port, uint8_t val) {
	switch (port & 0xff) {
	case 0x40: writeLatch(0, val); break;
	// 0x41 intentionally has no write handler (counter 1 = DRAM refresh).
	case 0x42: writeLatch(2, val); break;
	case 0x43: writeP43(val); break;
	default: break;
	}
}

} // namespace Startrek

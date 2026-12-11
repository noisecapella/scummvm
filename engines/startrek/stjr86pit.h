#ifndef STJR86PIT_H
#define STJR86PIT_H
#include <cstdint>

namespace Startrek {

/* ------------------------------------------------------------------ 8253/8254 PIT
 * Transcription of the oracle's hardware/timer.cpp (DOSBox 0.74-3), retimed from
 * DOSBox's PIC event queue (PIC_AddEvent / PIC_FullIndex, whose "delay" is in
 * milliseconds - see include/pic.h) onto an explicit host-millisecond clock, because
 * the STJR core is instruction-based and the backend drives time via tick().
 *
 * Ports (TIMER ctor in timer.cpp):
 *   0x40/0x41/0x42  counter 0/1/2   read  -> read_latch (read_state machine)
 *                                   write -> write_latch (write_state machine)
 *                                   NOTE: 0x41 has NO write handler (counter 1 is the
 *                                   DRAM-refresh counter, not user programmable).
 *   0x43            control word    write -> write_p43;  NO read handler (reads 0xff)
 *
 * Counter 0 OUT raises IRQ0 (INT 08h -> the BIOS tick, romTimerTick).
 * Counter 2 OUT gates the PC speaker (TIMER_SetGate2 <- port 0x61 bit).
 *
 * Reset state mirrors the TIMER constructor exactly (cntr/mode/read_state/...).
 * All counter values are derived from (nowMs - startMs) exactly like the oracle's
 * counter_latch()/counter_output() derive them from (PIC_FullIndex() - start).
 */
struct StjrPit {
	static constexpr double PIT_TICK_RATE = 1193182.0;   // Hz (include/timer.h)

	struct Counter {
		uint32_t cntr = 0;          // loaded count (0 means 65536, or 10000 when BCD)
		double   delay = 0.0;       // ms per full count cycle = cntr / RATE * 1000
		double   startMs = 0.0;     // emulated-ms timestamp the countDown (re)started at
		uint16_t readLatch = 0;
		uint16_t writeLatch = 0;
		uint8_t  mode = 0;          // 0..5 (control word maps 6->2, 7->3)
		uint8_t  readState = 0;     // 0=MSB,then LSB  1=LSB only  2=MSB only  3=LSB,then MSB
		uint8_t  writeState = 0;
		bool     bcd = false;
		bool     goReadLatch = true;
		bool     newMode = true;
		bool     counterStatusSet = false;
		bool     counting = false;
		bool     updateCount = false;
	};
	Counter ctr[3];

	double   nowMs = 0.0;           // current emulated time (ms), advanced by tick()
	bool     gate2 = false;         // counter-2 gate (PC-speaker data bit, port 0x61)
	bool     irq0Pending = false;   // counter-0 OUT asserted since the last drain
	uint64_t irq0Count = 0;         // total IRQ0 requests raised (diagnostics / no-loss drain)
	bool     latchedStatus = false;
	uint8_t  latchedStatusVal = 0;
	bool     latchedStatusLocked = false;

	// IRQ0 rate-generator scheduling (oracle PIT0_Event, retimed onto nowMs).
	bool     irq0Scheduled = false; // counter-0 event armed (mode != 0)
	double   nextIrq0Ms = 0.0;      // emulated-ms timestamp of the next IRQ0 request

	void reset();                                   // TIMER ctor state
	uint8_t read(uint16_t port);                    // 0x40/0x41/0x42 (0x43 -> caller returns 0xff)
	void    write(uint16_t port, uint8_t val);      // 0x40/0x42/0x43 (0x41 ignored)
	void    setGate2(bool in);                      // TIMER_SetGate2 (speaker gate)
	void    tick(double ms);                        // advance the clock; may raise irq0Pending
	bool    drainIrq0();                            // consume a pending IRQ0 request

	bool    counterOutput(int counter);             // OUT pin level (oracle counter_output)
	uint16_t currentCount(int counter);             // present-count (oracle counter_latch)

private:
	void counterLatch(int counter);                 // fill readLatch from (nowMs - startMs)
	void writeLatch(int counter, uint8_t val);      // port 0x40/0x42 write
	uint8_t readLatch(int counter);                 // port 0x40/0x41/0x42 read
	void writeP43(uint8_t val);                     // control word
	void scheduleIrq0();                            // arm counter-0 rate generator
	bool counterOutputRaw(int counter) const;       // counter_output without side effects
};

} // namespace Startrek
#endif

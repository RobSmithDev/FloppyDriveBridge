/* CommonBridgeTemplate for *UAE
*
* Copyright (C) 2021-2024 Robert Smith (@RobSmithDev)
* https://amiga.robsmithdev.co.uk
*
* This file is multi-licensed under the terms of the Mozilla Public
* License Version 2.0 as published by Mozilla Corporation and the
* GNU General Public License, version 2 or later, as published by the
* Free Software Foundation.
*
* MPL2: https://www.mozilla.org/en-US/MPL/2.0/
* GPL2: https://www.gnu.org/licenses/old-licenses/gpl-2.0.en.html
*
* This file, along with currently active and supported interfaces
* are maintained from by GitHub repo at
* https://github.com/RobSmithDev/FloppyDriveBridge
*/

//////////////////////////////////////////////////////////////////////////////////////////
// As both the implementations (as far as the "bridge" is concerned are almost identical
// I have merged the common parts into this class so only the differences are in the 
// respective ones.  This is a good template for future devices to base off of
//////////////////////////////////////////////////////////////////////////////////////////
//


// [FIX6-WIN] The diagnostic log (FIX2/FIX5) uses getenv/fopen; MSVC treats C4996 as an error in this project
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <thread>
#include <functional>
#include <queue>
#include <chrono>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <mutex>


#include "floppybridge_abstract.h"
#include "CommonBridgeTemplate.h"
#include "writeSeam.h"
#include "RotationExtractor.h"
#include "SerialIO.h"

// [FIX2-LOG] Diagnostic event log. Enabled only when the environment variable FLOPPYBRIDGE_LOG holds a file path,
// e.g.  FLOPPYBRIDGE_LOG=/tmp/fb.log amiberry
static FILE* g_fbLog = nullptr;
static bool g_fbLogChecked = false;
static std::mutex g_fbLogLock;
static std::chrono::time_point<std::chrono::steady_clock> g_fbLogStart;

// [FIX5-S1] Lines go to a 1 MB stdio buffer that is flushed at most every 100 ms (no background thread,
// so nothing can run after the library is unloaded), instead of a disk write per line.
static std::chrono::time_point<std::chrono::steady_clock> g_fbLastFlush;
static bool fbLogOn() {
	if (!g_fbLogChecked) {
		std::lock_guard lock(g_fbLogLock);
		if (!g_fbLogChecked) {
			const char* path = getenv("FLOPPYBRIDGE_LOG");
			if (path && path[0]) {
				g_fbLog = fopen(path, "w");
				g_fbLogStart = std::chrono::steady_clock::now();
				if (g_fbLog) {
					setvbuf(g_fbLog, nullptr, _IOFBF, 1 << 20);
					fprintf(g_fbLog, "FloppyBridge diagnostic log (fix1+fix2+fix3+fix5-S2a.2), timestamps in seconds.microseconds\n");
					fflush(g_fbLog);
				}
			}
			g_fbLogChecked = true;
		}
	}
	return g_fbLog != nullptr;
}

static void fbLogV(const char* tag, const char* fmt, va_list args) {
	if (!fbLogOn()) return;
	const long long us = (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_fbLogStart).count();
	std::lock_guard lock(g_fbLogLock);
	fprintf(g_fbLog, "%6lld.%06lld %-4s ", us / 1000000, us % 1000000, tag);
	vfprintf(g_fbLog, fmt, args);
	fputc('\n', g_fbLog);
	if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_fbLastFlush).count() >= 100) {
		fflush(g_fbLog);
		g_fbLastFlush = std::chrono::steady_clock::now();
	}
}

static void fbLog(const char* tag, const char* fmt, ...) {
	va_list args;
	va_start(args, fmt);
	fbLogV(tag, fmt, args);
	va_end(args);
}

// [FIX5-S1] Same log, callable from the device interface files
void fbLogExternal(const char* tag, const char* fmt, ...) {
	va_list args;
	va_start(args, fmt);
	fbLogV(tag, fmt, args);
	va_end(args);
}

// [FIX20b] physical writes queued or in progress (writeShortToBuffer clears m_writePending, so it cannot be used)
static std::atomic<int> fbHwWritesInFlight{ 0 };

static long long fbMsSince(const std::chrono::time_point<std::chrono::steady_clock>& t) {
	return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
}

static long long fbUsSince(const std::chrono::time_point<std::chrono::steady_clock>& t) {
	return (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t).count();
}

static const char* fbModeName(FloppyBridge::BridgeMode m) {
	switch (m) {
	case FloppyBridge::BridgeMode::bmFast: return "Normal";
	case FloppyBridge::BridgeMode::bmCompatible: return "Compatible";
	case FloppyBridge::BridgeMode::bmTurboAmigaDOS: return "Turbo";
	case FloppyBridge::BridgeMode::bmStalling: return "Stalling";
	default: return "?";
	}
}

#ifdef HIGH_RESOLUTION_MODE
HIGH_RESOLUTION_MODE is not required and just uses up more memory(revolution extractor)
#endif


#ifdef OUTPUT_TIME_IN_NS
OUTPUT_TIME_IN_NS should not be set(revolution extractor)
#endif


// Assume a disk rotates every at 300rpm.
// Assume the bitcel size is 2uSec
// This means 5 revolutions per second
// Each revolution is 200 milliseconds
// 200ms / 2uSec = 100000 bits
// 100000 bits is 12500 bytes
// Assume the drive spin speed tolerance is +/- 3%, so 
// Biggest this can be is: 12886 bytes (-3 %)
// Perfect this can be is: 12500 bytes 
// Smallest this can be is: 12135 bytes (+3 %)
#define THEORETICAL_MINIMUM_TRACK_LENGTH			12134

// Speed to report to WinUAE while in 'garbage' mode (1000 is normal, *should* be between 700 (fast) and 3000 (slow))
// This "cheat" makes things a little more reliable with some loaders.  Not sure why.
#define DRIVE_GARBAGE_SPEED							6000

// The 'bit' to return during this garbage time.  
#define DRIVE_GARBAGE_VALUE							1

// Auto-sense the disk, just like Amiga OS will, be do this if it hasn't 
#define DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL	3000

// We need to poll the drive once theres a disk in there to know when it's been removed.  This is the poll interval
#define DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL		500

// Auto-sense the disk, just like Amiga OS will, be do this if it hasn't - Fast mode used for no-click check
#define DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL_FAST	250

// We need to poll the drive once theres a disk in there to know when it's been removed.   - Fast mode used for no-click check
#define DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL_FAST	250


// Auto-sense the disk, just like Amiga OS will, be do this if it hasn't - this is for non dick change hardware
#define DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL_NODSKCHG 3000

// We need to poll the drive once theres a disk in there to know when its been removed.   this is for disk change compatible hardware
#define DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL_NODSKCHG 3000

// The cylinder number that precomp should begin at
#define WRITE_PRECOMP_START 40

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#endif

// Flags from WINUAE
CommonBridgeTemplate::CommonBridgeTemplate(FloppyBridge::BridgeMode bridgeMode, FloppyBridge::BridgeDensityMode bridgeDensity, bool shouldAutoCache, bool useSmartSpeed) :
	m_currentWriteStartMfmPosition(0), m_delayStreaming(false), m_driveResetStatus(false), m_driveStreamingData(false), m_isCurrentlyHeadCheating(false), m_inHDMode(false),
	m_control(nullptr), m_currentTrack(0), m_actualCurrentCylinder(0), m_writeProtected(false), m_diskInDrive(false), m_firstTrackMode(false), m_autocacheModifiedCurrentCylinder(false),
	m_bridgeMode(bridgeMode), m_bridgeDensity(bridgeDensity), m_motorSpinningUp(false), m_motorIsReady(false), m_isMotorRunning(false), m_autoCacheMotorStatus(false), m_useSmartSpeed(useSmartSpeed),
	m_readBufferAvailable(false), m_floppySide(DiskSurface::dsLower), m_actualFloppySide(DiskSurface::dsLower), m_shouldAutoCache(shouldAutoCache), m_pll(true, true), m_readLoops(0),
	m_lastSeek(std::chrono::steady_clock::now()) {

	memset(&m_mfmRead, 0, sizeof(m_mfmRead));;
	m_pll.setRotationExtractor(&m_extractor);
}

// Change to a different bridge-mode (in real-time)
void CommonBridgeTemplate::changeBridgeMode(FloppyBridge::BridgeMode bridgeMode) {
	m_bridgeMode = bridgeMode;
}

// Change to a different bridge-density (in real-time)
void CommonBridgeTemplate::changeBridgeDensity(FloppyBridge::BridgeDensityMode bridgeDensity) {
	m_bridgeDensity = bridgeDensity;
}

// Quick confirmation from UAE that we're actually on the same side
void CommonBridgeTemplate::setSurface(bool side) {
	switchDiskSide(side);
}

// Free
CommonBridgeTemplate::~CommonBridgeTemplate() {
	terminate();
}

// If it returns TRUE, this is the next cylinder and side that should be cached in the background because there is NO data for it
bool CommonBridgeTemplate::getNextTrackToAutoCache(int& cylinder, DiskSurface& side) {
	if (!m_shouldAutoCache) return false;

	// Plan is cache track 0-10, 40-50, and then fill in.
	for (cylinder = 0; cylinder < 10; cylinder++) {
		for (int s = 0; s < 2; s++) {
			if (!m_mfmRead[cylinder][s].current.ready) {
				side = (DiskSurface)s;
				return true;
			}
		}
	}

	// Now the 40-50
	for (cylinder = 40; cylinder < 50; cylinder++) {
		for (int s = 0; s < 2; s++) {
			if (!m_mfmRead[cylinder][s].current.ready) {
				side = (DiskSurface)s;
				return true;
			}
		}
	}

	// Now fill in the rest
	for (cylinder = 10; cylinder < 40; cylinder++) {
		for (int s = 0; s < 2; s++) {
			if (!m_mfmRead[cylinder][s].current.ready) {
				side = (DiskSurface)s;
				return true;
			}
		}
	}

	for (cylinder = 50; cylinder < 80; cylinder++) {
		for (int s = 0; s < 2; s++) {
			if (!m_mfmRead[cylinder][s].current.ready) {
				side = (DiskSurface)s;
				return true;
			}
		}
	}

	return false;
}

// Handle disk side change
void CommonBridgeTemplate::switchDiskSide(const bool side) {
	// Just to be 100% sure this is working right
	DiskSurface incommingSide = side ? DiskSurface::dsUpper : DiskSurface::dsLower;

	if (incommingSide != m_floppySide) {
		fbLog("SIDE", "cyl %d side %d  cached=%d", m_currentTrack, side ? 1 : 0, (int)m_mfmRead[m_currentTrack][side ? 1 : 0].current.ready);
		resetWriteBuffer();
		m_floppySide = incommingSide;
		if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
			std::lock_guard lock(m_readBufferAvailableLock);
			m_readBufferAvailable = false;
		}
		queueCommand(QueueCommand::qcSelectDiskSide, side, !m_isCurrentlyHeadCheating);
	}
}

// Add a command for the thread to process
void CommonBridgeTemplate::queueCommand(const QueueCommand command, const int optionI, const bool shouldAbortStreaming) {
	QueueInfo info{};
	info.command = command;
	info.option.i = optionI;

	pushOntoQueue(info, shouldAbortStreaming);
}

// Add a command for the thread to process
void CommonBridgeTemplate::queueCommand(const QueueCommand command, const bool optionB, const bool shouldAbortStreaming) {
	QueueInfo info{};
	info.command = command;
	info.option.b = optionB;

	pushOntoQueue(info, shouldAbortStreaming);
}

// Add to queue
void CommonBridgeTemplate::pushOntoQueue(const QueueInfo& infoIn, const bool shouldAbortStreaming, bool insertAtStart) {
	QueueInfo info = infoIn;
	info.queuedAt = std::chrono::steady_clock::now();  // [FIX5-S2a]
	{
		std::lock_guard lock(m_queueProtect);
		if (insertAtStart) m_queue.push_front(info); else m_queue.push_back(info);
	}

	// A little sneaky trick.  If there's a command to move on, but we have like 90% of the data and we don't have a complete reading for that track yet, it makes sense to carry on and finish it.
	if ((m_driveStreamingData) && ((m_bridgeMode == FloppyBridge::BridgeMode::bmStalling) || m_extractor.isNearlyReady()) && (!m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current.ready)) return;
	if (m_firstTrackMode) return;  // don't stop me now

	// Make it drop out of streaming if that's what its doing
	if (shouldAbortStreaming && (!m_writeCompletePending) && (!m_writePending)) abortDiskReading();
}

// Process the queue.  Return TRUE if the thread should quit
bool CommonBridgeTemplate::processQueue() {
	QueueInfo cmd{};

	{
		std::lock_guard lock(m_queueProtect);
		// Check the statue again under lock to *make sure* it actually contains something
		if (m_queue.empty()) return false;

		cmd = m_queue.front();
		m_queue.pop_front();
	}

	// Special exit condition
	if (cmd.command == QueueCommand::qcTerminate) {
		return true;
	}

	// [FIX5-S2a] How long did a seek / side change wait before the drive thread could act on it?
	if (g_fbLog && ((cmd.command == QueueCommand::qcGotoToTrack) || (cmd.command == QueueCommand::qcSelectDiskSide))) {
		if (cmd.command == QueueCommand::qcGotoToTrack)
			fbLog("QLAT", "seek to cyl %d side %d started %lld us after the emulator asked", cmd.option.i >> 1, cmd.option.i & 1, fbUsSince(cmd.queuedAt));
		else
			fbLog("QLAT", "side %d select started %lld us after the emulator asked", cmd.option.b ? 1 : 0, fbUsSince(cmd.queuedAt));
	}

	processCommand(cmd);

	return false;
}

// Returns TRUE if we should be making a manual check for the presence of a disk
bool CommonBridgeTemplate::isReadyForManualDiskCheck() {
	const auto timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_lastDiskCheckTime).count();
	
	if (supportsDiskChange()) {
		if ((m_currentTrack == 0) && (m_directMode)) {
			return ((timePassed > DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL_FAST) && (m_diskInDrive)) ||
				((timePassed > DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL_FAST) && (!m_diskInDrive));
		} else
		return ((timePassed > DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL) && (m_diskInDrive)) ||
			   ((timePassed > DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL) && (!m_diskInDrive));
	}
	else {
		// This version we cant detect disk change to easily.  So we do it less often as it impacts the disk more.
		return ((timePassed > DISKCHANGE_ONCE_INSERTED_CHECK_INTERVAL_NODSKCHG) && (m_diskInDrive)) ||
			   ((timePassed > DISKCHANGE_BEFORE_INSERTED_CHECK_INTERVAL_NODSKCHG) && (!m_diskInDrive));
	}
}

// The main thread
void CommonBridgeTemplate::mainThread() {
	m_lastDiskCheckTime = std::chrono::steady_clock::now();

	for (;;) {
		// Extract processing needed?
		poll();

		// Check if the motor should be disabled.
		checkMotorOff();

		bool lastDiskState = m_diskInDrive;
		bool diskInDrive = m_diskInDrive;

		{
			bool autoCachingRequired = false;
			if (m_shouldAutoCache && (!m_directMode)) {
				int nextCylinder;
				DiskSurface nextSurface;
				autoCachingRequired = getNextTrackToAutoCache(nextCylinder, nextSurface);
			}
		}
		
		if (!m_queue.empty()) {
			if (processQueue())
				return;
		}
		else {
			// Trigger background reading if we're not busy
			if (m_motorIsReady) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				const auto timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_delayStreamingStart).count();
				if ((!m_delayStreaming) || ((m_delayStreaming) && (timePassed > 100)))
					handleBackgroundDiskRead();
			}
			else {
				handleBackgroundCaching();
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}			


			// If the queue is empty, the motor isn't on, and we think there's a disk in the drive we periodically check as we don't have any other way to find out
			if (isReadyForManualDiskCheck() && m_queue.empty()) {

				// Monitor for disk
				fbLog("DCHK", "manual disk check (supportsDiskChange=%d)", (int)supportsDiskChange());
				if (!supportsDiskChange()) {
					diskInDrive = attemptToDetectDiskChange();
				}
				else {
					// This may cause the drive to temporarily step
					diskInDrive = getDiskChangeStatus(true);
				}
				m_lastDiskCheckTime = std::chrono::steady_clock::now();

				m_writeProtected = checkWriteProtectStatus(false);
			}
		}

		if (m_motorSpinningUp) {
			const auto timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_motorSpinningUpStart).count();
			if (timePassed >= getDriveSpinupTime()) {
				m_firstTrackMode = !(m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current.ready || m_mfmRead[m_actualCurrentCylinder][1-(int)m_actualFloppySide].current.ready);
				m_motorSpinningUp = false;
				m_motorIsReady = true;
				m_hwMotorSpinning = true;  // [FIX3]
				fbLog("HWMO", "motor READY after %lld ms, firstTrackMode=%d", (long long)timePassed, (int)m_firstTrackMode);
			}
		}


		if (supportsDiskChange()) 
			diskInDrive = getDiskChangeStatus(false);

		if (lastDiskState != diskInDrive) {
			fbLog("DISK", "disk %s", diskInDrive ? "INSERTED" : "REMOVED (cache cleared)");
			// Erase track cache 
			if (!diskInDrive) {
				resetMFMCache();
				m_inHDMode = false;
			}
			else {
				m_writeProtected = checkWriteProtectStatus(true);
				// Request the type of disk before we let the OS know a disk has actually been inserted
				internalCheckDiskDensity(true);
			}

			m_diskInDrive = diskInDrive;
		}
	}
}

// Internally check the disk density
void CommonBridgeTemplate::internalCheckDiskDensity(bool newDiskInserted) {
	switch (m_bridgeDensity) {
	case FloppyBridge::BridgeDensityMode::bdmAuto:
		// Run the test
		if (m_diskInDrive || newDiskInserted) {
			// To do this properly we should be on track 0, lower side.
			setCurrentCylinder(0);
			setActiveSurface(DiskSurface::dsLower);

			checkDiskType();

			// Revert
			setActiveSurface(m_actualFloppySide);
			setCurrentCylinder(m_actualCurrentCylinder);
		}
		else {
			forceDiskDensity(false);
		}
		break;

	case FloppyBridge::BridgeDensityMode::bdmDDOnly:
		forceDiskDensity(false);
		break;

	case FloppyBridge::BridgeDensityMode::bdmHDOnly:
		forceDiskDensity(true);
		break;
	}
	m_inHDMode = _getDriveTypeID() == DriveTypeID::dti35HD;
}

// Reset the previously setup queue
void CommonBridgeTemplate::resetMFMCache() {
	std::lock_guard lock(m_switchBufferLock);

	for (int a = 0; a < MAX_CYLINDER_BRIDGE; a++)
		for (int c = 0; c < 2; c++) {
			m_mfmRead[a][c].startBitPatterns.valid = false;
			memset(&m_mfmRead[a][c].next, 0, sizeof(m_mfmRead[a][c].next));
			memset(&m_mfmRead[a][c].current, 0, sizeof(m_mfmRead[a][c].current));
			memset(&m_mfmRead[a][c].last, 0, sizeof(m_mfmRead[a][c].last));
		}
	resetWriteBuffer();
	m_extractor.newDisk(m_inHDMode);
	m_pll.reset();
	
	std::lock_guard lockbuff(m_readBufferAvailableLock);
	m_readBufferAvailable = false;

	m_writePending = false;
	m_writeComplete = false;
	m_lastWroteTo = -1;
}

// Scans the MFM data to see if this track should allow smart speed or not based on timing data
void CommonBridgeTemplate::checkSmartSpeed(const int cylinder, const DiskSurface side, MFMCache& track) {
	// By default, say "no"
	track.supportsSmartSpeed = false;

	// Typically copy protection is on the first 3 tracks anyway
	if (cylinder <= 3) return;    // this actually isn't needed for Lemmings etc, the code below catches it!

	// Step 1: Find the average speed
#ifdef HIGH_RESOLUTION_MODE
	uint64_t total = 0;
	for (unsigned int mfmPositionBits = 0; mfmPositionBits < track.amountReadInBits; mfmPositionBits++) {
		const int mfmPositionBit = 7 - (mfmPositionBits & 7);
		total += track.mfmBuffer[mfmPositionBits>>3].speed[mfmPositionBit];
	}
	total /= track.amountReadInBits;
#else
	uint64_t total = 0;
	unsigned int totalBytes = (track.amountReadInBits + 7) / 8;
	for (unsigned int byte = 0; byte < totalBytes; byte++)
		total += track.mfmBuffer[byte].speed;
	total /= totalBytes;
#endif
	// total=100 means exact proper normal speed

	// If a little too far out?
	if (total > 120) return;
	if (total < 80) return;

	// Step 2: Scan the data and see how much differs from this
	unsigned int differ = 0;
	const int threshold = 4;
#ifdef HIGH_RESOLUTION_MODE
	for (unsigned int mfmPositionBits = 0; mfmPositionBits < track.amountReadInBits; mfmPositionBits++) {
		const int mfmPositionBit = 7 - (mfmPositionBits & 7);
		if (abs((int)track.mfmBuffer[mfmPositionBits >> 3].speed[mfmPositionBit] - (int)total) > threshold) differ++;
	}
	total /= track.amountReadInBits;
#else
	for (unsigned int byte = 0; byte < totalBytes; byte++)
		if (abs((int)track.mfmBuffer[byte].speed - (int)total) > threshold) differ++;
#endif

	if (differ > 75) return;

	track.supportsSmartSpeed = true;
}

// Save a new disk side and switch it in if it can be
void CommonBridgeTemplate::saveNextBuffer(const int cylinder, const DiskSurface side) {
	MFMCaches& cache = m_mfmRead[cylinder][(int)side];

	// [PATCH] Check smart speed BEFORE the buffer is flagged ready, so the emulator thread can't be swapping it meanwhile
	if ((m_useSmartSpeed) && (!cache.next.ready) && (cache.next.amountReadInBits > 0)) {
		checkSmartSpeed(cylinder, side, cache.next);
	}

	bool wentLive = false;
	{
		std::lock_guard lock(m_switchBufferLock);
		cache.next.ready = cache.next.amountReadInBits > 0;

		// [PATCH] Decide AND perform the go-live under the same lock (previously the test was done unlocked)
		if ((cache.next.ready) && (!cache.current.ready)) {
			internalSwitchCylinderLocked(cylinder, side);
			wentLive = true;
		}
	}

	if (wentLive) fbLog("LIVE", "cyl %d side %d  %d bits  (emulator on cyl %d side %d, %lld ms since seek)", cylinder, (int)side,
		m_mfmRead[cylinder][(int)side].current.amountReadInBits, m_currentTrack, (int)m_floppySide, fbMsSince(m_lastSeek));
	// [FIX19] Opt-in (FLOPPYBRIDGE_FASTFIRST=1): after motor-on / disk insert (first-track mode) the emulator got no data until
	// BOTH sides of the first cylinder had been read (~0.7 s after spin-up, ~1.2 s after motor on). X-Copy gives up after ~1 s and
	// reports "no disk" on the first Start (bugs/008). End first-track mode as soon as the track the emulator is on has gone live.
	static int fbFastFirst = -1;
	if (fbFastFirst < 0) {
		const char* e = getenv("FLOPPYBRIDGE_FASTFIRST");
		fbFastFirst = (e && e[0] == '0') ? 0 : 1;   // [2.1] default ON; FLOPPYBRIDGE_FASTFIRST=0 = original behaviour
		fbLog("CONF", "[FIX19] end first-track mode when the current track goes live (FLOPPYBRIDGE_FASTFIRST) = %s", fbFastFirst ? "ON" : "off");
	}
	if ((fbFastFirst == 1) && (wentLive) && (m_firstTrackMode) && (cylinder == m_currentTrack) && (side == m_floppySide)) {
		m_firstTrackMode = false;
		fbLog("FRST", "[FIX19] first-track mode ended early: cyl %d side %d live, %lld ms since motor on", cylinder, (int)side, fbMsSince(m_dbgMotorOnTime));
	}
	if ((wentLive) && (cylinder == m_currentTrack) && (side == m_floppySide)) {
		std::lock_guard lock(m_readBufferAvailableLock);
		m_readBufferAvailable = true;
		m_readBufferAvailableFlag.notify_one();
	}
}

// [FIX24] Copy protections like Copylock (Cannon Fodder disk 2, cyl 0 side 1) have sectors written about 5% faster and slower and
// measure how long they take to read. Such a track is now delivered with its real timing. All other tracks are delivered a little
// faster than a real drive (71%), which is the speed they always had because of the calculation error in RotationExtractor.
#ifndef OUTPUT_TIME_IN_NS
#ifndef HIGH_RESOLUTION_MODE
static void fbPrepareTrackSpeed(const int cylinder, const int side, RotationExtractor::MFMSample* data, const unsigned int bytes) {
	const unsigned int windowBytes = 512;
	unsigned int lowest = 0xFFFFFFFF, highest = 0;
	for (unsigned int start = 0; start + windowBytes <= bytes; start += windowBytes / 2) {
		unsigned int total = 0;
		for (unsigned int pos = 0; pos < windowBytes; pos++) total += data[start + pos].speed;
		lowest = std::min(lowest, total);
		highest = std::max(highest, total);
	}
	// More than 6% between the fastest and the slowest part? A drive's own speed only wobbles by 1-2%
	if ((highest) && ((highest - lowest) * 100ULL > lowest * 6ULL)) {
		fbLog("PROT", "[FIX24] cyl %d side %d has variable bit timing (%u%% to %u%%), served with its real timing", cylinder, side, lowest / windowBytes, highest / windowBytes);
		return;
	}
	for (unsigned int pos = 0; pos < bytes; pos++) data[pos].speed = 71;
}
#endif
#endif

// [PATCH] Copy a finished revolution from the private scratch buffer into the shared 'next' buffer
void CommonBridgeTemplate::publishRevolution(const int cylinder, const DiskSurface side, const unsigned int dataLengthInBits) {
	MFMCache& dest = m_mfmRead[cylinder][(int)side].next;
	unsigned int bytes = (dataLengthInBits + 7) / 8;
	if (bytes > MFM_BUFFER_MAX_TRACK_LENGTH) bytes = MFM_BUFFER_MAX_TRACK_LENGTH;
	fbPrepareTrackSpeed(cylinder, (int)side, m_readScratch, bytes);  // [FIX24]
	{
		std::lock_guard lock(m_switchBufferLock);
		dest.ready = false;
		memcpy(dest.mfmBuffer, m_readScratch, bytes * sizeof(RotationExtractor::MFMSample));
		dest.amountReadInBits = (int)std::min<unsigned int>(dataLengthInBits, bytes * 8);
	}
	saveNextBuffer(cylinder, side);
}

// Handle reading the disk data in the background while the queue is idle
void CommonBridgeTemplate::handleBackgroundDiskRead() {
	// Disabled in Direct mode
	if (m_directMode && (!m_firstTrackMode)) return;

	// Don't do anything until the motor is ready.  The flag that checks for disk change will also report spin ready status if the drive hasn't spun up properly yet
	if (!((m_motorIsReady) && (!m_motorSpinningUp))) {
		if (m_shouldAutoCache) handleBackgroundCaching();
		return;
	}

	// If we already have the next buffer full then stop
	if (m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next.ready) {
		if (m_shouldAutoCache) handleBackgroundCaching();
		return;
	}

	// Make sure the right surface is selected
	if (!setActiveSurface(m_actualFloppySide)) return;
	bool flipSide = false;

	// Restore the correct cylinder
	if (m_autocacheModifiedCurrentCylinder) {
		if (!setCurrentCylinder(m_actualCurrentCylinder)) return;
		m_autocacheModifiedCurrentCylinder = false;
	}

	uint32_t trackRead = 0;

	// Switch this depending on whats going on
	// [FIX10] Experimental (FLOPPYBRIDGE_NORMALINDEX=1): Normal/Turbo also cut revolutions at the physical index, like Compatible.
	// Disks written from SCP/IPF by gw have the track splice at the index; cutting elsewhere puts the seam between two
	// different revolutions inside game data (Cannon Fodder disk 1, cyl 1 side 1: loader loops, stripes).
	static int fbNormalIndex = -1;
	if (fbNormalIndex < 0) {
		const char* e = getenv("FLOPPYBRIDGE_NORMALINDEX");
		fbNormalIndex = (e && e[0] == '1') ? 1 : 0;   // [FIX23] default 0 = read from any position, join checked, result still starts at the index; 1 = 2.1 behaviour (waits for the index)
		fbLog("CONF", "FIX10 index-aligned revolutions in Normal (FLOPPYBRIDGE_NORMALINDEX) = %s", fbNormalIndex ? "ON" : "off ([FIX23] fast read from any position, falls back to the index)");
		fbLog("CONF", "[FIX26] revolutions read from the index are always complete, [FIX27] the join allows for a slip at the end of a write");
	}
	const bool fbUseIndex = (m_firstTrackMode || (fbNormalIndex == 1) || (m_bridgeMode == FloppyBridge::BridgeMode::bmCompatible) || (m_bridgeMode == FloppyBridge::BridgeMode::bmStalling));
	m_extractor.setAlwaysUseIndex(fbUseIndex);

	{
		// Scope it
		MFMCache& trackData = m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next;
		trackData.amountReadInBits = 0;
		trackData.ready = false;

		m_driveStreamingData = true;
		bool revolutionExtracted = false;

		// Grab full revolutions if possible.
		ReadResponse r =  readData(m_pll, MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].startBitPatterns,
			[this, &trackData, &flipSide, &revolutionExtracted, &trackRead](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
				publishRevolution(m_actualCurrentCylinder, m_actualFloppySide, dataLengthInBits);  // [PATCH]
				revolutionExtracted = true;
				trackRead++;

				// Stop!
				if (m_directMode) return false;

				// This is a little cache prediction, but could cause issues with things needing to re-read the same track over and over.  However eventually it will continue anyway
				if (m_bridgeMode != FloppyBridge::BridgeMode::bmStalling && m_bridgeMode != FloppyBridge::BridgeMode::bmCompatible && !m_inHDMode || m_firstTrackMode) {
					// So, as a little speed up.  Is the other side of this track in memory?
					if (!m_mfmRead[m_actualCurrentCylinder][1 - (int)m_actualFloppySide].current.ready) {
						// No.  Is anything else going on?
						if (m_queue.empty()) {
							// No. 
							flipSide = true;
							return false;
						}
					}
				}
				
				// If we have everything then stop
				if (!m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next.ready) return false;

				// Stop if too many
				if (trackRead >= 10) return false;
				m_readLoops++;

				// Else read another revolution
				return !m_queue.empty();
			});
		if (r != ReadResponse::rrOK) fbLog("RERR", "read error %d at cyl %d", (int)r, m_actualCurrentCylinder);
		switch (r) {
			case ReadResponse::rrNoDiskInDrive:
				 m_diskInDrive = false;
				 m_delayStreaming = true;
				 m_delayStreamingStart = std::chrono::steady_clock::now();
				 resetMFMCache();
				 m_inHDMode = false;
				 break;

			case ReadResponse::rrOK:
				if (!m_diskInDrive) {
					m_diskInDrive = true;
					m_delayStreaming = false;
					m_lastDiskCheckTime = std::chrono::steady_clock::now();
					m_inHDMode = false;
				}
				else {
					if ((revolutionExtracted) && (!m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next.ready)) {

						// Try for a re-play
						MFMCache& trackData = m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next;
						trackData.amountReadInBits = 0;
						trackData.ready = false;

						m_pll.rePlayData(MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].startBitPatterns,
							[this, &trackData, &flipSide, &revolutionExtracted](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
								publishRevolution(m_actualCurrentCylinder, m_actualFloppySide, dataLengthInBits);  // [PATCH]
								return false;
							});
					}

				}
				break;
		}
	}

	// Did the reader want us to flip sides?
	if (flipSide && m_diskInDrive) {
		DiskSurface flipSurface = m_actualFloppySide == DiskSurface::dsLower ? DiskSurface::dsUpper : DiskSurface::dsLower;
		MFMCache& trackData = m_mfmRead[m_actualCurrentCylinder][(int)flipSurface].next;

		// Switch the read head
		if ((!trackData.ready) && (setActiveSurface(flipSurface))) {

			// If there still isn't any jobs to do, then start reading it.
			if (m_queue.empty()) {
				trackData.amountReadInBits = 0;

				// Let the world know what we're doing.
				m_isCurrentlyHeadCheating = true;

				unsigned int oldRevolutionTime = m_extractor.getRevolutionTime();
				if (m_firstTrackMode) m_extractor.newDisk(m_inHDMode);
				bool trackWasRead = false;

				// [FIX23] The previous read may have fallen back to the index for its own track only
				m_extractor.setAlwaysUseIndex(fbUseIndex);

				// and go for it
				ReadResponse r = readData(m_pll, MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[m_actualCurrentCylinder][(int)flipSurface].startBitPatterns,
					[this, flipSurface, &trackData, &trackWasRead](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
						publishRevolution(m_actualCurrentCylinder, flipSurface, dataLengthInBits);  // [PATCH]
						trackWasRead = true;
						// We only want an initial one.
						return false;

					});
				if (r != ReadResponse::rrOK) fbLog("RERR", "read error %d at cyl %d", (int)r, m_actualCurrentCylinder);
				switch (r) {
				case ReadResponse::rrNoDiskInDrive:
					m_diskInDrive = false;
					m_delayStreaming = true;
					m_delayStreamingStart = std::chrono::steady_clock::now();
					m_inHDMode = false;
					resetMFMCache();
					break;

				case ReadResponse::rrOK:
					if (!m_diskInDrive) {
						m_diskInDrive = true;
						m_delayStreaming = false;
						m_lastDiskCheckTime = std::chrono::steady_clock::now();
						m_inHDMode = false;
					}
					else {
						if (m_firstTrackMode) {
							if (trackWasRead) {
								// Average the speed of both revolutions
								unsigned int newSpeed = m_extractor.getRevolutionTime();
								m_extractor.setRevolutionTime((newSpeed + oldRevolutionTime) / 2);
							}
							else {
								// Apply the first one... This shouldn't happen
								m_extractor.setRevolutionTime(oldRevolutionTime);
							}
						}

						if (!m_mfmRead[m_actualCurrentCylinder][(int)flipSurface].next.ready) {
							// Try for a re-play
							trackData.amountReadInBits = 0;
							trackData.ready = false;

							m_pll.rePlayData(MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[m_actualCurrentCylinder][(int)flipSurface].startBitPatterns,
								[this, &trackData, &flipSurface](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
									publishRevolution(m_actualCurrentCylinder, flipSurface, dataLengthInBits);  // [PATCH]
									return false;
								});
						}
					}
					break;
				}				

				m_isCurrentlyHeadCheating = false;
			}
		}
	}

	// Reset this flag if we have the first cylinder recorded with at least 1 revolution
	if (m_firstTrackMode) m_firstTrackMode = !(m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current.ready || m_mfmRead[m_actualCurrentCylinder][1 - (int)m_actualFloppySide].current.ready);

	// Stopped streaming
	m_driveStreamingData = false;

	// Just flag this so we don't get an immediate check - but only for the first 5 reads
	if (m_readLoops<5) m_lastDiskCheckTime = std::chrono::steady_clock::now();
}

// Return TRUE if we're at the INDEX marker - we fake the start of the buffer being where the index marker is.
bool CommonBridgeTemplate::isMFMPositionAtIndex(int mfmPositionBits) {
	if (m_directMode) return 0;

	if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
		return (mfmPositionBits == 0) || (mfmPositionBits == m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits);
	}
	return mfmPositionBits == 0;
}

// Return the maximum size of the internal track buffer in BITS
int CommonBridgeTemplate::maxMFMBitPosition() {
	if (m_directMode) return 0;

	if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready)
		if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits)
			return m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits;

	// If there is no buffer ready, it's difficult to tell WinUAE what it wants to know, as we don't either.  So we supply a absolute MINIMUM that *should* be available on a disk
	// As this is dynamically read each time it *shouldn't* be a problem and by the time it hopefully reaches it the buffer will have gone live
	return std::max(THEORETICAL_MINIMUM_TRACK_LENGTH * 8, m_mfmRead[m_currentTrack][(int)m_floppySide].next.amountReadInBits);
}

// This is called to switch to a different copy of the track so multiple revolutions can be read
void CommonBridgeTemplate::mfmSwitchBuffer(bool side) {
	if (m_directMode) return;
	if (fbLogOn()) {
		const MFMCaches& c = m_mfmRead[m_currentTrack][side ? 1 : 0];
		fbLog("IDX", "cyl %d side %d  cur=%d/%d next=%d/%d last=%d/%d", m_currentTrack, side ? 1 : 0,
			(int)c.current.ready, c.current.amountReadInBits, (int)c.next.ready, c.next.amountReadInBits, (int)c.last.ready, c.last.amountReadInBits);
	}

	switchDiskSide(side);
	internalSwitchCylinder(m_currentTrack, m_floppySide);
}

// This is called to switch to a different copy of the track so multiple revolutions can be read
void CommonBridgeTemplate::internalSwitchCylinder(const int cylinder, const DiskSurface side) {
	std::lock_guard lock(m_switchBufferLock);
	internalSwitchCylinderLocked(cylinder, side);
}

// [PATCH] Copy one cache buffer into another so that 'ready' only becomes true once the data is fully in place.
// Important on ARM (Raspberry Pi) where stores can become visible to the other thread out of order.
template<typename CacheT> static void safeCopyCache(CacheT& dest, const CacheT& src) {
	dest.ready = false;
	std::atomic_thread_fence(std::memory_order_seq_cst);
	unsigned int bytes = (src.amountReadInBits > 0) ? (unsigned int)((src.amountReadInBits + 7) / 8) : 0;
	if (bytes > MFM_BUFFER_MAX_TRACK_LENGTH) bytes = MFM_BUFFER_MAX_TRACK_LENGTH;
	if (bytes) memcpy(dest.mfmBuffer, src.mfmBuffer, bytes * sizeof(RotationExtractor::MFMSample));
	dest.amountReadInBits = src.amountReadInBits;
	dest.supportsSmartSpeed = src.supportsSmartSpeed;
	std::atomic_thread_fence(std::memory_order_release);
	dest.ready = src.ready;
}

void CommonBridgeTemplate::internalSwitchCylinderLocked(const int cylinder, const DiskSurface side) {
	MFMCaches& cache = m_mfmRead[cylinder][(int)side];

	// [FIX11] (FLOPPYBRIDGE_STICKYREV) removed in release 2.1 - never tested.
	// Is there a new one?
	if (cache.next.ready) {
		// New one is ready.  If the current one is valid swap it to old
		// [FIX21] ...but not our own copy of a write: the real read-back replaces it for good, no alternating between the two
		if (cache.currentIsWritten) {
			cache.currentIsWritten = false;
			cache.last.ready = false;
			// [FIX25] The copy and the real revolution differ in length and one sector lies on the index: serve one joined revolution first
			static int fbWriteSeam = -1;
			if (fbWriteSeam < 0) {
				const char* e = getenv("FLOPPYBRIDGE_WRITESEAM");
				fbWriteSeam = (e && e[0] == '0') ? 0 : 1;   // default ON; FLOPPYBRIDGE_WRITESEAM=0 = release 2.2 behaviour
				fbLog("CONF", "[FIX25] seamless change from written copy to read-back (FLOPPYBRIDGE_WRITESEAM) = %s", fbWriteSeam ? "ON" : "off");
			}
			if ((fbWriteSeam == 1) && (cache.current.ready) && (cache.writtenTailBits > 0)) {
				const int copyBits = cache.current.amountReadInBits;
				const int joined = joinWrittenCopyToReal(cache.current.mfmBuffer, copyBits, cache.next.mfmBuffer, cache.next.amountReadInBits,
					cache.writtenTailBits, (int)(MFM_BUFFER_MAX_TRACK_LENGTH * 8));
				fbLog("SEAM", "[FIX25] cyl %d side %d copy %d bits -> real %d bits, joined revolution %d bits%s", cylinder, (int)side, copyBits,
					cache.next.amountReadInBits, joined, joined ? "" : " (no joint found, plain change)");
				if (joined) {
					safeCopyCache(cache.last, cache.next);
					cache.current.amountReadInBits = joined;
					cache.next.amountReadInBits = 0;
					cache.next.ready = false;
					cache.currentIsJoined = true;
				}
			}
		} else
		if (cache.currentIsJoined) {
			// [FIX25] Newer real data already here: the joined revolution must not come back
			cache.currentIsJoined = false;
			cache.last.ready = false;
		} else
		if (cache.current.ready) {
			safeCopyCache(cache.last, cache.current);
		}

		// and replace it
		if (!cache.currentIsJoined) {   // [FIX25]
			safeCopyCache(cache.current, cache.next);
			cache.next.amountReadInBits = 0;
			cache.next.ready = false;
		}
	} else // No new one? Do we have an old one we're cycling around?
		if (cache.last.ready) {
			std::swap(cache.current, cache.last);
			if (cache.currentIsJoined) {   // [FIX25] the real data takes over, the joined revolution is never served again
				cache.currentIsJoined = false;
				cache.last.ready = false;
			}
		}

	if (m_writeCompletePending) {
		std::lock_guard write_lock(m_writeLockCompleteFlag);
		m_writeCompletePending = false;
		m_writeComplete = true;
		m_lastWroteTo = (cylinder * 2) + ((int)side);
	}
	else m_lastWroteTo = -1;
}

// Get the speed at this position.  1000=100%.  
int CommonBridgeTemplate::getMFMSpeed(const int mfmPositionBits) {
	if (m_directMode) return 1000;
	if (mfmPositionBits < 0) return DRIVE_GARBAGE_SPEED;
	if (!isReady()) return DRIVE_GARBAGE_SPEED;

	if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
		if (m_lastWroteTo == ((m_currentTrack * 2) + (int)m_floppySide)) {
			// We just write to this, but to help with any re-tries, we'll slow this down
			if (m_mfmRead[m_currentTrack][(int)m_floppySide].next.ready) m_lastWroteTo = -1; else {
				// Force normal speed
				return 1000;
			}
		}

		// This shouldn't happen
		if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits < 1) return 1000;

		if (m_inHDMode) return 100; else
			if ((m_bridgeMode == FloppyBridge::BridgeMode::bmTurboAmigaDOS) || (((m_bridgeMode == FloppyBridge::BridgeMode::bmFast) || (m_bridgeMode == FloppyBridge::BridgeMode::bmCompatible)) && (m_mfmRead[m_currentTrack][(int)m_floppySide].current.supportsSmartSpeed))) return 100;

		const int modPositionBit = mfmPositionBits % m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits;

		// Get the 'bit' we're reading
		const int mfmPositionByte = modPositionBit >> 3;

#ifdef HIGH_RESOLUTION_MODE
		const int mfmPositionBit = 7 - (modPositionBit & 7);
		int speed = (10 * (int)(m_mfmRead[m_currentTrack][(int)m_floppySide].current.mfmBuffer[mfmPositionByte].speed[mfmPositionBit]));
#else
		int speed = (10 * (int)(m_mfmRead[m_currentTrack][(int)m_floppySide].current.mfmBuffer[mfmPositionByte].speed));
#endif
		if (speed < 700)  speed = 700;
		if (speed > 3000)  speed = 3000;
		
		return speed;
	}

	return DRIVE_GARBAGE_SPEED;
}

// Returns TRUE if data is ready and available
bool CommonBridgeTemplate::isMFMDataAvailable() {
	if (m_directMode) return false;
	if (m_bridgeMode == FloppyBridge::BridgeMode::bmStalling) return true;
	return m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready;
}

// Requests an entire track of data.  Returns 0 if the track is not available
// The return value is the wrap point in bits (last byte is shifted to MSB) or in Direct mode, just the number of bits received
// resyncRotation is ignored in direct mode
int CommonBridgeTemplate::getMFMTrack(bool side, unsigned int track, bool resyncRotation, const int bufferSizeInBytes, void* output) {
	fbLog("GTRK", "getMFMTrack cyl %u side %d direct=%d", track, side ? 1 : 0, (int)m_directMode);
	if (m_directMode) {
		threadLockControl(true);

		// Goto the correct track
		if ((m_actualCurrentCylinder != track) || (m_currentTrack != track) || m_autocacheModifiedCurrentCylinder) {  // [FIX6]
			if (!setCurrentCylinder(track)) {
				threadLockControl(false);
				return false;
			}
			m_actualCurrentCylinder = track;
			m_currentTrack = track;
			m_autocacheModifiedCurrentCylinder = false;
			m_lastWroteTo = -1;
		}

		// Do the write
		DiskSurface _side = side ? DiskSurface::dsUpper : DiskSurface::dsLower;
		{  // [FIX6] always re-select: the flip-side read-ahead may have left the head on the other side
			m_actualFloppySide = _side;
			setActiveSurface(_side);
		}

		m_linearExtractor.setOutputBuffer(output, bufferSizeInBytes);
		// Switch to linear extractor
		m_pll.setRotationExtractor(&m_linearExtractor);

		ReadResponse r = readLinearData(m_pll);
		// put it back!
		m_pll.setRotationExtractor(&m_extractor);

		// Prevent disk check while we're doing this
		m_lastDiskCheckTime = std::chrono::steady_clock::now();

		// Release thread
		threadLockControl(false);

		// Finalise the output and get the mumber of bits
		return m_linearExtractor.finaliseAndGetNumBits();
	}

	// Be in the right place
	gotoCylinder(track, side);

	if (m_bridgeMode != FloppyBridge::BridgeMode::bmStalling) {
		if (!isReady()) return 0;
	}
	else {
		if (!m_motorIsReady) return 0;
		if (!m_diskInDrive) return 0;
	}
	if (bufferSizeInBytes < 1) return 0;

	if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
		if (m_bridgeMode == FloppyBridge::BridgeMode::bmStalling) {
			const unsigned int DelayBetweenChecksMS = 5;
			const auto TimeToWait = std::chrono::milliseconds(1200);  // [PATCH] was 450

			// Try to wait
			std::unique_lock<std::mutex> lck(m_readBufferAvailableLock);
			m_readBufferAvailableFlag.wait_for(lck, TimeToWait, [this] { return m_readBufferAvailable; });

			if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) return 0;
		} else 
			return 0;
	}
	RotationExtractor::MFMSample* sample = m_mfmRead[m_currentTrack][(int)m_floppySide].current.mfmBuffer;

	const int bitsRemaining = m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits;
	const int bytesToCopy = std::min((bitsRemaining + 7) / 8, bufferSizeInBytes);
	unsigned char* outByte = (unsigned char*)output;
	
	for (int byte = 0; byte < bytesToCopy; byte++) {
		*outByte++ = sample->mfmData;
		sample++;
	}
	
	return bitsRemaining;
}

// Read a single bit from the data stream.   this should call triggerReadWriteAtIndex where appropriate
// [FIX2-LOG] Wrapper: serve the bit, then record whether real data was served
bool CommonBridgeTemplate::getMFMBit(const int mfmPositionBits) {
	const bool r = getMFMBitRaw(mfmPositionBits);
	if (g_fbLog && (!m_directMode)) {
		dbgTrackDataState();

		// [FIX5-S2a] How fast does the emulator move through the track in real time?
		// Counts how far the bit position advances (calls repeat the same position, so counting calls overstated it ~3x).
		// A real disk delivers about 50,700 bits per 100 ms (DD, 300 rpm).
		if (m_dbgLastPos >= 0) {
			const int d = mfmPositionBits - m_dbgLastPos;
			if ((d > 0) && (d < 4096)) m_dbgPendingBits += (unsigned int)d;
			else if ((d < 0) && (mfmPositionBits < 4096)) m_dbgPendingBits += (unsigned int)mfmPositionBits;  // wrapped at the end of the track
		}
		m_dbgLastPos = mfmPositionBits;

		m_dbgBitCalls++;
		if ((m_dbgBitCalls & 255) == 0) {
			const auto now = std::chrono::steady_clock::now();
			long long us = (long long)std::chrono::duration_cast<std::chrono::microseconds>(now - m_dbgWinStart).count();
			if ((us >= 100000) || (us < 0)) {
				if (m_dbgWinTotal) {
					char line[256];
					int p = 0;
					for (int i = 0; i < 20; i++) p += snprintf(line + p, sizeof(line) - p, "%u ", m_dbgBuckets[i] / 256);
					fbLog("EMUR", "cyl %d side %d  %u bits/100ms (disk ~50700), %u calls  per 5ms bits x256: %s", m_currentTrack, (int)m_floppySide, m_dbgWinBits, m_dbgWinTotal, line);
				}
				for (int i = 0; i < 20; i++) m_dbgBuckets[i] = 0;
				m_dbgWinTotal = 0;
				m_dbgWinBits = 0;
				m_dbgWinStart = now;
				us = 0;
			}
			int b = (int)(us / 5000);
			if (b > 19) b = 19;
			m_dbgBuckets[b] += m_dbgPendingBits;
			m_dbgWinBits += m_dbgPendingBits;
			m_dbgPendingBits = 0;
			m_dbgWinTotal += 256;
		}
	}
	return r;
}

void CommonBridgeTemplate::dbgTrackDataState() {
	// reason bits: 1=motor not ready, 2=spinning up, 4=no disk, 8=first-track mode, 16=track not cached yet
	int reason = 0;
	if (!m_motorIsReady) reason |= 1;
	if (m_motorSpinningUp) reason |= 2;
	if (!m_diskInDrive) reason |= 4;
	if (m_firstTrackMode) reason |= 8;
	if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) reason |= 16;
	if (m_bridgeMode == FloppyBridge::BridgeMode::bmStalling) reason &= ~(2 | 8);  // stalling ignores these
	const int trk = (m_currentTrack * 2) + (int)m_floppySide;

	if (reason) {
		if ((!m_dbgNoData) || (trk != m_dbgNoDataTrack)) {
			if (m_dbgNoData) fbLog("DATA", "cyl %d side %d  NO DATA ended by track change after %lld ms, %lu bit reads", m_dbgNoDataTrack / 2, m_dbgNoDataTrack & 1, fbMsSince(m_dbgNoDataStart), m_dbgNoDataCount);
			m_dbgNoData = true;
			m_dbgNoDataReason = reason;
			m_dbgNoDataTrack = trk;
			m_dbgNoDataCount = 0;
			m_dbgNoDataStart = std::chrono::steady_clock::now();
			fbLog("DATA", "cyl %d side %d  NO DATA start, reason=%d (mode %s, %lld ms since motor on, %lld ms since seek)", m_currentTrack, (int)m_floppySide, reason,
				fbModeName(m_bridgeMode), fbMsSince(m_dbgMotorOnTime), fbMsSince(m_lastSeek));
		}
		else if (reason != m_dbgNoDataReason) {
			fbLog("DATA", "cyl %d side %d  NO DATA reason now %d after %lld ms", m_currentTrack, (int)m_floppySide, reason, fbMsSince(m_dbgNoDataStart));
			m_dbgNoDataReason = reason;
		}
		m_dbgNoDataCount++;
	}
	else if (m_dbgNoData) {
		fbLog("DATA", "cyl %d side %d  data OK after %lld ms of NO DATA (%lu bit reads)", m_currentTrack, (int)m_floppySide, fbMsSince(m_dbgNoDataStart), m_dbgNoDataCount);
		m_dbgNoData = false;
	}
}

bool CommonBridgeTemplate::getMFMBitRaw(const int mfmPositionBits) {
	if (m_directMode) return false;

	if (m_bridgeMode != FloppyBridge::BridgeMode::bmStalling) {
		if (!isReady()) return DRIVE_GARBAGE_VALUE;
	} else {
		// [FIX3] Stalling mode: if the motor is spinning up, stall until it's ready (max 1 s) rather than return garbage
		if ((!m_motorIsReady) && (m_isMotorRunning) && (m_diskInDrive)) {
			const auto waitStart = std::chrono::steady_clock::now();
			for (int i = 0; (i < 250) && (!m_motorIsReady) && (m_isMotorRunning); i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(4));
			fbLog("STAL", "waited %lld ms for motor spin-up, ready=%d", fbMsSince(waitStart), (int)m_motorIsReady);
		}
		if (!m_motorIsReady) return DRIVE_GARBAGE_VALUE;
		if (!m_diskInDrive) return DRIVE_GARBAGE_VALUE;
		//if (!m_motorSpinningUp) return DRIVE_GARBAGE_VALUE;
	}
	if (mfmPositionBits < 0) return false; // weird, but this shouldn't happen

	if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
		std::atomic_thread_fence(std::memory_order_acquire);  // [PATCH]
		// This shouldn't happen
		if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits < 1) return DRIVE_GARBAGE_VALUE;

		const int modPositionBit = mfmPositionBits % m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits;
		// Internally manage loops until the data is ready
		const int mfmPositionByte = modPositionBit >> 3;
		const int mfmPositionBit = 7 - (modPositionBit & 7);

		return (m_mfmRead[m_currentTrack][(int)m_floppySide].current.mfmBuffer[mfmPositionByte].mfmData & (1 << mfmPositionBit)) != 0;
	}

	// Given the reading is quick enough mostly this is ok.  It kinda simulates the drive settling time, just a little extended
	if (m_bridgeMode != FloppyBridge::BridgeMode::bmStalling) return DRIVE_GARBAGE_VALUE;

	// Allow a little bit of head settling time
	if ((!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) && (!m_writePending)) {
		const auto timePassedSinceSeek = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_lastSeek).count();
		if (timePassedSinceSeek < 5) 
			return 0;
	}
	
	// Try to wait for the data.  A full revolution should be about 200ms, but given its trying to INDEX align, worse case this could be approx 400ms.
	// Average should be 300ms based on starting to read when the head is at least half way from the index.
	const unsigned int DelayBetweenChecksMS = 5;
	const auto DelayBetweenChecks = std::chrono::milliseconds(DelayBetweenChecksMS);

	// Extra time if data was written.
	const unsigned int dataWaitTime = (m_writePending || m_delayStreaming) ? 2000 : 1200;  // [PATCH] was 1500 : 450

	for (unsigned int a = 0; a < dataWaitTime / DelayBetweenChecksMS; a++) {  // [PATCH] was hard-coded 450
		// Causes a delay of 5ms or until a buffer is made live
		{
			std::unique_lock<std::mutex> lck(m_readBufferAvailableLock);
			m_readBufferAvailableFlag.wait_for(lck, DelayBetweenChecks, [this] { return m_readBufferAvailable; });
		}

		// No full buffer ready yet.
		if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
			std::atomic_thread_fence(std::memory_order_acquire);  // [PATCH]
			if (m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits < 1) return 0;
			const int modPositionBit = mfmPositionBits % m_mfmRead[m_currentTrack][(int)m_floppySide].current.amountReadInBits;
			// Internally manage loops until the data is ready
			const int mfmPositionByte = modPositionBit >> 3;
			const int mfmPositionBit = 7 - (modPositionBit & 7);
			// If a buffer is available, go for it!
			return (m_mfmRead[m_currentTrack][(int)m_floppySide].current.mfmBuffer[mfmPositionByte].mfmData & (1 << mfmPositionBit)) != 0;
		}
	}

	// If we get here, we give up and return nothing. So we behave like no data
	fbLog("STAL", "cyl %d side %d  stalling wait TIMED OUT after %u ms", m_currentTrack, (int)m_floppySide, dataWaitTime);
	return 0;
}

// Called if you do something which is classed as a manual check for disk presence etc
void CommonBridgeTemplate::updateLastManualCheckTime() {
	m_lastDiskCheckTime = std::chrono::steady_clock::now();
}

// Returns TRUE when the last command requested has completed
bool CommonBridgeTemplate::isReady() { 
	// All of these cause "not ready"
	return (m_motorIsReady) && (!m_motorSpinningUp) && (m_diskInDrive) && (!m_firstTrackMode);
};

// Handle caching track data in the background
void CommonBridgeTemplate::handleBackgroundCaching() {
	if (!m_shouldAutoCache) return;
	if (m_directMode) return;
	if (!m_queue.empty()) return;
	if (m_lastWroteTo >= 0) return;  // don't do this if a write is happening
	if (!m_diskInDrive) {
		// Turn off the motor if its not needed and we started it
		if (m_motorIsReady || m_motorSpinningUp) return;
		if (m_autoCacheMotorStatus) {
			m_autoCacheMotorStatus = false;
			m_hwMotorSpinning = false;  // [FIX3]
			setMotorStatus(false);
		}
		return;
	}

	const auto timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_delayStreamingStart).count();
	if ((m_delayStreaming) && (timePassed < 100)) return;

	// Check if we should do this
	int nextCylinder;
	DiskSurface nextSurface;
	if (!getNextTrackToAutoCache(nextCylinder, nextSurface)) {
		// Nothing left to cache.
		
		if (m_motorIsReady || m_motorSpinningUp) return;
		// Turn off the motor if its not needed and we started it
		if (m_autoCacheMotorStatus) {
			m_autoCacheMotorStatus = false;
			m_hwMotorSpinning = false;  // [FIX3]
			setMotorStatus(false);
		}
		return;
	}

	// Does the OS think the motor is already running?
	if (!m_motorIsReady) {
		// It's on a spin-up.  Stop. It's the OS's turn now
		if (m_motorSpinningUp) return;

		// Have we internally turned the motor on?
		if (!m_autoCacheMotorStatus) {
			m_autoCacheMotorStatus = true;
			setMotorStatus(true);
			m_autoCacheMotorStart = std::chrono::steady_clock::now();
		}
	}

	// We can finally do something.
	if ((m_autoCacheMotorStatus) && (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_autoCacheMotorStart).count() > getDriveSpinupTime())) {
		// Lets read a single rotation
		if (!setActiveSurface(nextSurface)) return;
		if (!setCurrentCylinder(nextCylinder)) return;
		m_autocacheModifiedCurrentCylinder = true;
		m_extractor.setAlwaysUseIndex(true);

		// Scope it
		MFMCache& trackData = m_mfmRead[nextCylinder][(int)nextSurface].next;
		trackData.amountReadInBits = 0;
		trackData.ready = false;

		m_driveStreamingData = true;
		bool revolutionExtracted = false;

		// Grab full revolutions if possible.
		ReadResponse r = readData(m_pll, MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[nextCylinder][(int)nextSurface].startBitPatterns,
			[this, &revolutionExtracted , &trackData, nextCylinder, nextSurface](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
				publishRevolution(nextCylinder, nextSurface, dataLengthInBits);  // [PATCH]
				revolutionExtracted = true;

				// Stop
				return false;

			});

		// Re-play the data with jitter
		if (revolutionExtracted) {
			m_pll.rePlayData(MFM_BUFFER_MAX_TRACK_LENGTH, m_readScratch, m_mfmRead[nextCylinder][(int)nextSurface].startBitPatterns,
				[this, &trackData, nextCylinder, nextSurface](RotationExtractor::MFMSample* mfmData, const unsigned int dataLengthInBits) -> bool {
					publishRevolution(nextCylinder, nextSurface, dataLengthInBits);  // [PATCH]

					// Stop
					return false;

				});
		}

		if (r != ReadResponse::rrOK) fbLog("RERR", "read error %d at cyl %d", (int)r, m_actualCurrentCylinder);
		switch (r) {
		case ReadResponse::rrNoDiskInDrive:
			m_diskInDrive = false;
			m_delayStreaming = true;
			m_delayStreamingStart = std::chrono::steady_clock::now();
			resetMFMCache();
			m_inHDMode = false;
			break;

		case ReadResponse::rrOK:
			if (!m_diskInDrive) {
				m_diskInDrive = true;
				m_delayStreaming = false;
				m_lastDiskCheckTime = std::chrono::steady_clock::now();
				m_inHDMode = false;
			}
			break;
		}
		m_driveStreamingData = false;
		m_lastDiskCheckTime = std::chrono::steady_clock::now();
	}	
}

// Manage motor status
void CommonBridgeTemplate::internalSetMotorStatus(bool enabled) {
	if (m_shouldAutoCache) {
		// Do something different here
		if (enabled) {
			if (m_autoCacheMotorStatus) {
				// Do nothing, its coming online anyway
				return;
			}
			else {
				setMotorStatus(true);
				m_autoCacheMotorStatus = true;
				m_autoCacheMotorStart = std::chrono::steady_clock::now();
			}
		}
		else {
			// Switch off the motor eh?
			int c;
			DiskSurface s;
			// Is there still data to be read?
			if (getNextTrackToAutoCache(c, s)) {
				// Ignore it.
			}
			else {
				// Turn off the motor
				m_autoCacheMotorStatus = false;
				m_hwMotorSpinning = false;  // [FIX3]
				setMotorStatus(false);
			}
		}
	} 
	else {
		if (!enabled) m_hwMotorSpinning = false;  // [FIX3]
		setMotorStatus(enabled);
		m_autoCacheMotorStatus = false;
	}
}

// Check if the motor should be turned off
void CommonBridgeTemplate::checkMotorOff() {
	if (!m_motorTurnOffEnabled) return;

	const auto timePassed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_motorTurnOffStart).count();
	// Time passed.  We can turn the drive back off
	if (timePassed >= getDriveSpinupTime()) {
		m_motorTurnOffEnabled = false;

		QueueInfo cmd{};
		cmd.command = QueueCommand::qcMotorOff;
		cmd.option.b = false;
		pushOntoQueue(cmd, true, true);
	}
}

// Handle processing the command
void CommonBridgeTemplate::processCommand(const QueueInfo& info) {
	// See what command is being ran
	switch (info.command) {
	case QueueCommand::qcResetDrive:
		m_hwMotorSpinning = false;  // [FIX3]
		fbLog("RST", "hw reset");
		// Delete all future writes
		{
			std::lock_guard lock(m_pendingWriteLock);
			m_pendingTrackWrites.clear();
			fbHwWritesInFlight = 0;   // [FIX20b]
		}
		m_writePending = false;
		m_writeComplete = true;
		m_autoCacheMotorStatus = false;
		m_hwMotorSpinning = false;  // [FIX3]
		setMotorStatus(false);
		internalSetMotorStatus(false);
		m_autoCacheMotorStatus = false;
		m_firstTrackMode = false;
		m_motorTurnOffEnabled = false;
		m_motorSpinningUp = false;
		m_writeCompletePending = false;
		m_motorIsReady = false;
		m_driveLockReleased = true;
		m_driveLockReady = false;
		m_isMotorRunning = false;		
		m_readLoops = 0;
		m_lastSeek = std::chrono::steady_clock::now();
		resetMFMCache();
		// Get some real disk status values
		if (supportsDiskChange()) {
			m_diskInDrive = getDiskChangeStatus(true);
		}
		else {
			m_diskInDrive = attemptToDetectDiskChange();
		}
		{
			std::lock_guard lock(m_driveResetStatusFlagLock);
			m_driveResetStatus = true;
			m_driveResetStatusFlag.notify_one();
		}
		break;

	case QueueCommand::qcMotorOn:
		fbLog("HWMO", "hw motor ON (spin-up wait %d ms)", (int)getDriveSpinupTime());
		m_motorTurnOffEnabled = false;
		internalSetMotorStatus(true);
		m_firstTrackMode = false;
		m_motorSpinningUp = true;
		m_motorSpinningUpStart = std::chrono::steady_clock::now();
		m_readLoops = 0;
		break;

	case QueueCommand::qcNoClickSeek:
		if (m_actualCurrentCylinder == 0) {
			// If it fails, simulate it
			if (!performNoClickSeek()) {
				setCurrentCylinder(1);
				setCurrentCylinder(0);
				m_readLoops = 0;
			}
		}
		break;

	case QueueCommand::qcGotoToTrack:
		// Now supports side switch too
		{	const DiskSurface newSide = (info.option.i & 1) ? DiskSurface::dsUpper : DiskSurface::dsLower;
			if (m_actualFloppySide != newSide) {
				m_actualFloppySide = newSide;
				setActiveSurface(m_actualFloppySide);
			}
		}		
		{
			const auto seekStart = std::chrono::steady_clock::now();
			const int fromCyl = m_actualCurrentCylinder;
			const bool ok = setCurrentCylinder(info.option.i >> 1);
			fbLog("HEAD", "hw seek %d -> %d side %d took %lld us%s", fromCyl, info.option.i >> 1, info.option.i & 1, fbUsSince(seekStart), ok ? "" : "  FAILED");
		}
		m_actualCurrentCylinder = info.option.i >> 1;
		m_autocacheModifiedCurrentCylinder = false;
		m_lastWroteTo = -1;
		m_readLoops = 0;
		break;

	case QueueCommand::qcMotorCancelOff:
		// [FIX3] Emulator switched the motor back on before the delayed hardware motor-off happened.
		m_motorTurnOffEnabled = false;
		if (!m_hwMotorSpinning) {
			// Lost the race: the motor was switched off meanwhile, so do a normal spin-up
			fbLog("HWMO", "cancel-off too late, hw motor was already off -> normal spin-up");
			m_motorIsReady = false;
			internalSetMotorStatus(true);
			m_firstTrackMode = false;
			m_motorSpinningUp = true;
			m_motorSpinningUpStart = std::chrono::steady_clock::now();
			m_readLoops = 0;
		}
		else fbLog("HWMO", "pending motor-off cancelled, motor kept spinning");
		break;

	case QueueCommand::qcMotorOffDelay:
		m_motorTurnOffEnabled = true;
		m_motorTurnOffStart = std::chrono::steady_clock::now();
		break;

	case QueueCommand::qcMotorOff:
		m_hwMotorSpinning = false;  // [FIX3]
		fbLog("HWMO", "hw motor OFF");
		m_motorTurnOffEnabled = false;
		internalSetMotorStatus(false);
		m_motorSpinningUp = false;
		m_motorIsReady = false;
		m_lastWroteTo = -1;
		m_readLoops = 0;
		break;

	case QueueCommand::qcSelectDiskSide:
		m_actualFloppySide = info.option.b ? DiskSurface::dsUpper : DiskSurface::dsLower;
		setActiveSurface(m_actualFloppySide);
		m_lastWroteTo = -1;
		m_readLoops = 0;
		break;

	// When we get here we signal we're here and wait to be released
	case QueueCommand::qcDirectLock:
		{
			std::lock_guard lock(m_directModeReadyLock);
			m_driveLockReady = true;
			m_driveLockReleased = false;
			m_directModeReady.notify_one();
		}
		{
			std::unique_lock lck(m_directModeReadyLock);
			m_directModeRelease.wait(lck, [this] { return m_driveLockReleased; });
		}
		break;

	case QueueCommand::writeMFMData:
		// Grab the item
		TrackToWrite track;
		{
			std::lock_guard lock(m_pendingWriteLock);
			if (m_pendingTrackWrites.empty()) return;
			track = m_pendingTrackWrites.front();
			m_pendingTrackWrites.erase(m_pendingTrackWrites.begin());
		}
		// Is there data to write?
		if (track.floppyBufferSizeBits) {
			// [FIX6] Always re-select the head and restore the cylinder before writing. The flip-side read-ahead
			// (Normal/Turbo) and auto-cache move the hardware head/cylinder without updating m_actual*, so the old
			// "only if changed" test could write the track onto the other side (or another cylinder).
			if ((m_actualCurrentCylinder != track.trackNumber) || m_autocacheModifiedCurrentCylinder) {
				m_actualCurrentCylinder = track.trackNumber;
				setCurrentCylinder(track.trackNumber);
				m_autocacheModifiedCurrentCylinder = false;
			}
			m_actualFloppySide = track.side;
			setActiveSurface(track.side);
			fbLog("WRIT", "hw write cyl %d side %d bits %u fromIndex=%d", track.trackNumber, (int)track.side, track.floppyBufferSizeBits, track.writeFromIndex ? 1 : 0);  // [FIX6] [FIX7-LOG]
			// This isn't great.  IF this fails it might be hard for WinUAE to know.
			// [FIX18] remember the emulator's view of this track (its bit positions) before the write wipes it
			static int fbWriteCache = -1;
			if (fbWriteCache < 0) {
				const char* e = getenv("FLOPPYBRIDGE_WRITECACHE");
				fbWriteCache = (e && e[0] == '0') ? 0 : 1;   // [2.1] default ON; FLOPPYBRIDGE_WRITECACHE=0 = original behaviour
				fbLog("CONF", "[FIX18] serve written data at once, no read-back wait (FLOPPYBRIDGE_WRITECACHE) = %s", fbWriteCache ? "ON" : "off");
			}
			static MFMCache fbWc;
			bool fbWcValid = false;
			// [FIX21] Only when the write starts at the index: then the served copy, a repeated write and the real read-back all have the
			// same layout. Otherwise the physical position of the write is unknown and the later swap spliced two layouts into one read.
			if ((fbWriteCache == 1) && (track.writeFromIndex)) {
				const MFMCaches& oc = m_mfmRead[track.trackNumber][(int)track.side];
				const MFMCache* base = oc.current.ready ? &oc.current : (oc.last.ready ? &oc.last : nullptr);
				int revBits = base ? base->amountReadInBits : 0;
				if ((revBits < 90000) || (revBits > (int)(MFM_BUFFER_MAX_TRACK_LENGTH * 8))) { revBits = m_inHDMode ? 202800 : 101400; base = nullptr; }
				const int revBytes = (revBits + 7) / 8;
				for (int i = 0; i < revBytes; i++) {
					if (base) fbWc.mfmBuffer[i] = base->mfmBuffer[i]; else { fbWc.mfmBuffer[i].mfmData = 0xAA;
#ifdef HIGH_RESOLUTION_MODE
						for (int b = 0; b < 8; b++) fbWc.mfmBuffer[i].speed[b] = 100;
#else
						fbWc.mfmBuffer[i].speed = 100;
#endif
					}
				}
				// overlay the written bits at the emulator's position (0 = index); the end of an over-long write overwrites its own start
				int pos = track.writeFromIndex ? 0 : (track.startMfmPosition % revBits);
				for (unsigned int j = 0; j < track.floppyBufferSizeBits; j++) {
					const int bit = (track.mfmBuffer[j >> 3] >> (7 - (j & 7))) & 1;
					unsigned char& d = fbWc.mfmBuffer[pos >> 3].mfmData;
					const unsigned char m = (unsigned char)(0x80 >> (pos & 7));
					if (bit) d |= m; else d &= ~m;
#ifdef HIGH_RESOLUTION_MODE
					fbWc.mfmBuffer[pos >> 3].speed[pos & 7] = 100;
#else
					fbWc.mfmBuffer[pos >> 3].speed = 100;
#endif
					if (++pos >= revBits) pos = 0;
				}
				fbWc.amountReadInBits = revBits;
				fbWc.supportsSmartSpeed = false;
				fbWc.ready = true;
				fbWcValid = true;
			}
			if (!writeData(track.mfmBuffer, track.floppyBufferSizeBits, track.writeFromIndex, m_actualCurrentCylinder >= WRITE_PRECOMP_START)) {
				// [FIX21] Nothing (reliable) reached the disk, e.g. it is write protected: do not serve the data as if it had, read the disk back
				fbWcValid = false;
				fbLog("WRIT", "  [FIX21] hw write FAILED (write protected or drive error), track will be read back");
			}
			// [FIX21] What is still waiting? WinUAE commits every track twice; an identical repeat is harmless, but newer data is not:
			// then the emulator must not be told "write complete" for it, nor be given this older version of the same track.
			bool fbNewerWrite = false, fbNewerSameTrack = false;
			{
				std::lock_guard lock(m_pendingWriteLock);
				for (const TrackToWrite& w : m_pendingTrackWrites) {
					const bool sameTrack = (w.trackNumber == track.trackNumber) && (w.side == track.side);
					if (sameTrack && (w.floppyBufferSizeBits == track.floppyBufferSizeBits) && (memcmp(w.mfmBuffer, track.mfmBuffer, (track.floppyBufferSizeBits + 7) / 8) == 0)) continue;
					fbNewerWrite = true;
					if (sameTrack) fbNewerSameTrack = true;
				}
			}
			// [FIX21] Repeat of what the emulator is already being served? Then leave it alone, it may be reading it right now
			bool fbAlreadyServed = false;
			if (fbWcValid) {
				std::lock_guard lock(m_switchBufferLock);
				const MFMCache& cur = m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current;
				if ((cur.ready) && (cur.amountReadInBits == fbWc.amountReadInBits)) {
					fbAlreadyServed = true;
					for (int i = 0; i < (fbWc.amountReadInBits + 7) / 8; i++)
						if (cur.mfmBuffer[i].mfmData != fbWc.mfmBuffer[i].mfmData) { fbAlreadyServed = false; break; }
				}
			}
			// Wipe the copies of the previous version of this
			if (!fbAlreadyServed) m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current.ready = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].last.ready = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next.ready = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].current.supportsSmartSpeed = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].last.supportsSmartSpeed = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].next.supportsSmartSpeed = false;
			m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide].startBitPatterns.valid = false;
			m_delayStreaming = false;
			if (fbWcValid) {
				// [FIX18] the emulator gets exactly what was written, immediately; the real read-back replaces it at a later index
				if ((!fbAlreadyServed) && (!fbNewerSameTrack)) {
					std::lock_guard lock(m_switchBufferLock);
					MFMCaches& served = m_mfmRead[m_actualCurrentCylinder][(int)m_actualFloppySide];
					safeCopyCache(served.current, fbWc);
					served.currentIsWritten = true;   // [FIX21]
					served.currentIsJoined = false;   // [FIX25]
					served.writtenTailBits = std::max(0, (int)track.floppyBufferSizeBits - fbWc.amountReadInBits);   // [FIX25]
				}
				m_lastWroteTo = (m_actualCurrentCylinder * 2) + ((int)m_actualFloppySide);
				if (!fbNewerWrite) {
					m_writePending = false;
					std::lock_guard write_lock(m_writeLockCompleteFlag);
					m_writeCompletePending = false;
					m_writeComplete = true;
				}
				fbLog("WRIT", "  [FIX18] write done, written data served at once (%d bits/rev, start 0)%s%s", fbWc.amountReadInBits,
					fbAlreadyServed ? " [FIX21] repeat, copy kept" : "", fbNewerWrite ? " [FIX21] newer write waiting, completion held back" : "");
			} else {
			// Delay the completion until we've read a track back
			if (!fbNewerWrite) {   // [FIX21]
				m_writeCompletePending = true;
				m_writePending = false;
			}
			}
			fbHwWritesInFlight--;   // [FIX20b]
		}

		break;

	default:
		break;
	}
}

// For direct mode, allows you to lock the main thread queue so you can directly use the drive
void CommonBridgeTemplate::threadLockControl(bool enter) {
	if (!m_directMode) return;

	if (!m_control) return;

	if (enter) {
		std::chrono::time_point<std::chrono::steady_clock> startTime = std::chrono::steady_clock::now();;

		if (!m_driveLockReleased) return;
		// Reset flags
		{
			std::lock_guard lock(m_directModeReadyLock);
			m_driveLockReady = false;
		}

		// Queue the request for exclusive access
		queueCommand(QueueCommand::qcDirectLock);
		// Wait for it
		std::unique_lock lck(m_directModeReadyLock);
		m_directModeReady.wait(lck, [this] { return m_driveLockReady; });


		const auto timePassedSinceSeek = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
	} else {
		std::chrono::time_point<std::chrono::steady_clock> startTime = std::chrono::steady_clock::now();;

		if (!m_driveLockReady) return;
		// Notify we're done
		std::lock_guard lock(m_directModeReadyLock);
		m_driveLockReleased = true;
		m_directModeRelease.notify_one();

		const auto timePassedSinceSeek = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
	}
}

// This is called prior to closing down, but should reverse initialise
void CommonBridgeTemplate::shutdown() {
	terminate();
	closeInterface();
}

// Called to reverse initialise.  This will automatically be called in the destructor too.
void CommonBridgeTemplate::terminate() {

	if (m_control) {
		queueCommand(QueueCommand::qcTerminate);

		if (m_control->joinable())
			m_control->join();

		delete m_control;
		m_control = nullptr;
	}

	m_lastError = "";
}

// Startup.  This will display an error message if there's an issue with the interface
bool CommonBridgeTemplate::initialise() {
	// Stop first
	if (m_control) shutdown();

	// Setup some initial values
	m_currentTrack = 0;
	m_isMotorRunning = false;
	m_motorIsReady = false;
	m_writeProtected = true;
	m_diskInDrive = false;
	m_inHDMode = false;
	m_autoCacheMotorStatus = false;
	m_actualFloppySide = DiskSurface::dsLower;
	m_floppySide = DiskSurface::dsLower;
	m_actualCurrentCylinder = m_currentTrack;

	// Clear down the queue
	{
		std::lock_guard lock(m_queueProtect);
		m_queue.clear();
	}
	
	m_lastError = "";

	// Setup
	if (openInterface(m_lastError)) {
		m_hwMotorSpinning = false;  // [FIX3]
		setMotorStatus(false);
		internalSetMotorStatus(false);
		m_autoCacheMotorStatus = false;
		setActiveSurface(m_actualFloppySide);
		setCurrentCylinder(0);

		// Get some real disk status values
		if (supportsDiskChange()) {
			m_diskInDrive = getDiskChangeStatus(true);
		}
		else {
			m_diskInDrive = attemptToDetectDiskChange();
		}
		m_writeProtected = checkWriteProtectStatus(true);
		// Request the type of disk before we let the OS know a disk has actually been inserted
		internalCheckDiskDensity(false); 

		// Startup the thread
		m_control = new std::thread([this]() {
#ifdef _WIN32
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
			struct sched_param sch;
			int policy;
			pthread_getschedparam(pthread_self(), &policy, &sch);
			policy = SCHED_RR;
			sch.sched_priority = sched_get_priority_max(policy); // boost priority
			pthread_setschedparam(pthread_self(), policy, &sch);
#endif
			this->mainThread();
		});

		// Success
		return true;
	}

	return false;
}

// Call to get the last error message.  Length is the size of the buffer in TCHARs, the function returns the size actually needed
const char* CommonBridgeTemplate::getLastErrorMessage() {
	return m_lastError.c_str();
}

// Reset the drive.  This should reset it to the state it would be at power up
bool CommonBridgeTemplate::resetDrive(int trackNumber) {
	fbLog("RST", "resetDrive(%d) mode=%s", trackNumber, fbModeName(m_bridgeMode));
	// Delete all future writes
	{
		std::lock_guard lock(m_pendingWriteLock);
		m_pendingTrackWrites.clear();
		fbHwWritesInFlight = 0;   // [FIX20b]
	} 

	// Reset flag
	{
		std::lock_guard lock(m_driveResetStatusFlagLock);
		m_driveResetStatus = false;
	}
	queueCommand(QueueCommand::qcResetDrive);

	// Wait for the reset to occur.  At this point we know the queue is also clear
	std::unique_lock lck(m_driveResetStatusFlagLock);
	m_driveResetStatusFlag.wait(lck, [this] { return m_driveResetStatus; });

	// Ready
	return true;
}

// Set the status of the motor. 
void CommonBridgeTemplate::setMotorStatus(bool side, bool turnOn) {
	switchDiskSide(side);

	if (m_isMotorRunning == turnOn) return;
	fbLog("MOTR", "emulator motor %s (side %d)", turnOn ? "ON" : "OFF", side ? 1 : 0);
	if (turnOn) m_dbgMotorOnTime = std::chrono::steady_clock::now();
	m_isMotorRunning = turnOn;

	// [FIX3] Motor switched OFF and straight back ON (Flood's loader does this between loads, often within 0-60 ms).
	// The physical motor never stopped (hardware turn-off is delayed by the spin-up time), so it's still at speed.
	// The original code forced a full 500 ms "spin-up" here, during which every mode served garbage instead of
	// the (already cached) track data -> the loader read junk and crashed.
	if ((turnOn) && (m_hwMotorSpinning) && (m_diskInDrive)) {
		{
			std::lock_guard lock(m_queueProtect);
			if (!m_queue.empty()) {
				switch (m_queue.back().command) {
				case QueueCommand::qcMotorOff:
				case QueueCommand::qcMotorOffDelay:
					m_queue.back().command = QueueCommand::qcNOP;
					break;
				default: break;
				}
			}
		}
		m_motorSpinningUp = false;
		m_motorIsReady = true;
		queueCommand(QueueCommand::qcMotorCancelOff, false, false);
		fbLog("MOTR", "[FIX3] motor still spinning -> ready immediately, no spin-up");
		return;
	}

	m_motorIsReady = false;
	m_motorSpinningUp = false;

	if (turnOn) {
		{
			// Remove any turn off commands in the queue
			std::lock_guard lock(m_queueProtect);
			if (!m_queue.empty()) {
				switch (m_queue.back().command) {
				case QueueCommand::qcMotorOff:
				case QueueCommand::qcMotorOffDelay:
					m_queue.back().command = QueueCommand::qcNOP;
					break;
				}
			}
		}
	
		queueCommand(QueueCommand::qcMotorOn);
	}
	else {
		queueCommand(QueueCommand::qcMotorOffDelay);
	}

}

// Handle the drive stepping to track -1 - this is used to 'no-click' detect the disk
void CommonBridgeTemplate::handleNoClickStep(bool side) {
	fbLog("NOCL", "no-click step (side %d)", side ? 1 : 0);
	switchDiskSide(side);

	queueCommand(QueueCommand::qcNoClickSeek);
	m_lastSeek = std::chrono::steady_clock::now();
}

// Seek to a specific track
void CommonBridgeTemplate::gotoCylinder(int trackNumber, bool side) {
	if (m_currentTrack != trackNumber) fbLog("SEEK", "cyl %d -> %d side %d  cached=%d", m_currentTrack, trackNumber, side ? 1 : 0,
		(trackNumber >= 0 && trackNumber < MAX_CYLINDER_BRIDGE) ? (int)m_mfmRead[trackNumber][side ? 1 : 0].current.ready : -1);
	if (m_currentTrack == trackNumber) {
		switchDiskSide(side);
		return;
	}
	m_floppySide = side ? DiskSurface::dsUpper : DiskSurface::dsLower;
	resetWriteBuffer();
	m_currentTrack = trackNumber;

	bool queueUpdated = false;

	// We want to see if there are other 'goto track' commands in the queue just before this one.  If there is, we can replace them
	{
		std::lock_guard lock(m_queueProtect);
		if (!m_queue.empty()) {
			if (m_queue.back().command == QueueCommand::qcGotoToTrack) {
				m_queue.back().option.i = (trackNumber * 2) + (side ? 1 : 0);
				queueUpdated = true;
				if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
					std::lock_guard lock(m_readBufferAvailableLock);
					m_readBufferAvailable = false;
				}
			}
		}
	}

	// Nope? Well we'll just add it then
	if (!queueUpdated) {
		if (!m_mfmRead[m_currentTrack][(int)m_floppySide].current.ready) {
			std::lock_guard lock(m_readBufferAvailableLock);
			m_readBufferAvailable = false;
		}

		queueCommand(QueueCommand::qcGotoToTrack, (trackNumber * 2) + (side ? 1 : 0), true);
	}

	m_lastSeek = std::chrono::steady_clock::now();
}

// Reset and clear out any data we have received thus far
void CommonBridgeTemplate::resetWriteBuffer() {
	m_currentWriteTrack.writeFromIndex = false;
	m_currentWriteTrack.floppyBufferSizeBits = 0;
	m_currentWriteTrack.trackNumber = -1;
	m_currentWriteStartMfmPosition = 0;
}

// A special mode that DISABLES FloppyBridge from auto-reading tracks and allows writeMFMTrackToBuffer and getMFMTrack to operate directly.
bool CommonBridgeTemplate::setDirectMode(bool directModeEnable) {
	m_directMode = directModeEnable;
	abortDiskReading();
	threadLockControl(true);
	threadLockControl(false);
	resetMFMCache();

	// Wait for queue to empty
	for (;;) {
		{
			std::lock_guard lock(m_queueProtect);
			if (m_queue.empty()) return true;
		}
#ifdef _WIN32
		Sleep(100);
#else
		usleep(100000);
#endif
	}

	return true;
}

#include <algorithm>
#include <cstring>

// write data to the MFM track buffer to be written to disk - poll isWriteComplete to check for completion
bool CommonBridgeTemplate::writeMFMTrackToBuffer(bool side, unsigned int track, bool writeFromIndex, int sizeInBytes, void* mfmData) {
	if (m_directMode) {
		threadLockControl(true);

		// Goto the correct track
		if ((m_actualCurrentCylinder != track) || (m_currentTrack != track) || m_autocacheModifiedCurrentCylinder) {  // [FIX6]
			if (!setCurrentCylinder(track)) {
				threadLockControl(false);
				return false;
			}
			m_actualCurrentCylinder = track;
			m_currentTrack = track;
			m_autocacheModifiedCurrentCylinder = false;
			m_lastWroteTo = -1;
		}

		// Do the write
		DiskSurface _side = side ? DiskSurface::dsUpper : DiskSurface::dsLower;
		{  // [FIX6] always re-select: the flip-side read-ahead may have left the head on the other side
			m_actualFloppySide = _side;
			setActiveSurface(_side);
		}
			
		bool ret = writeData((const unsigned char*)mfmData, sizeInBytes * 8, writeFromIndex, m_actualCurrentCylinder >= WRITE_PRECOMP_START);
		// Delay the completion until we've read a track back
		m_writeCompletePending = false;
		m_writePending = false;
		m_writeComplete = true;

		// Prevent disk check while we're doing this
		m_lastDiskCheckTime = std::chrono::steady_clock::now();

		// Release thread
		threadLockControl(false);

		return ret;
	}


	gotoCylinder(track, side);

	// Prevent background reading while we're busy
	m_delayStreaming = true;
	m_delayStreamingStart = std::chrono::steady_clock::now();
	abortDiskReading();

	sizeInBytes = std::min(sizeInBytes, (MFM_BUFFER_MAX_TRACK_LENGTH * 8) - 16);
#ifdef _WIN32
	memcpy_s(m_currentWriteTrack.mfmBuffer, sizeof(m_currentWriteTrack.mfmBuffer), mfmData, sizeInBytes);
#else
	memcpy(m_currentWriteTrack.mfmBuffer, mfmData, sizeInBytes);
#endif
	m_currentWriteTrack.floppyBufferSizeBits = sizeInBytes * 8;

	m_writePending = false;
	m_writeComplete = false;
	m_writeCompletePending = false;

	m_currentWriteTrack.trackNumber = track;
	m_currentWriteTrack.side = side ? DiskSurface::dsUpper : DiskSurface::dsLower;
	m_currentWriteStartMfmPosition = writeFromIndex ? 0 : 31;

	return commitWriteBuffer(side, track) > 0;
}

// Submits a single WORD of data received during a DMA transfer to the disk buffer.  This needs to be saved.  It is usually flushed when commitWriteBuffer is called
// You should reset this buffer if side or track changes
void CommonBridgeTemplate::writeShortToBuffer(bool side, unsigned int track, unsigned short mfmData, int mfmPosition) {
	gotoCylinder(track, side);

	// Prevent background reading while we're busy
	m_delayStreaming = true;
	m_delayStreamingStart = std::chrono::steady_clock::now();
	abortDiskReading();	

	// Check there is enough space left.  Bytes to bits, then 16 bits for the next block of data
	if (m_currentWriteTrack.floppyBufferSizeBits < (MFM_BUFFER_MAX_TRACK_LENGTH * 8) - 16) {
		if (m_currentWriteTrack.floppyBufferSizeBits == 0) {
			m_writePending = false;
			m_writeComplete = false;
			m_writeCompletePending = false;

			m_currentWriteTrack.trackNumber = track;
			m_currentWriteTrack.side = side ? DiskSurface::dsUpper : DiskSurface::dsLower;
			m_currentWriteStartMfmPosition = mfmPosition;
		}
		m_currentWriteTrack.mfmBuffer[m_currentWriteTrack.floppyBufferSizeBits >> 3] = mfmData >> 8;
		m_currentWriteTrack.mfmBuffer[(m_currentWriteTrack.floppyBufferSizeBits >> 3) + 1] = mfmData & 0xFF;
		m_currentWriteTrack.floppyBufferSizeBits += 16;
	}	
}
 
// Return TRUE if there is data ready to be committed to disk
bool CommonBridgeTemplate::isReadyToWrite() {
	return (m_currentWriteTrack.floppyBufferSizeBits);
}

// Requests that any data received via writeShortToBuffer be saved to disk. The side and track should match against what you have been collected
// and the buffer should be reset upon completion.  You should return the new track length (maxMFMBitPosition) with optional padding if needed
// [FIX20] set when the emulator has been told a write finished; a later identical commit is then a real (re)write, not a duplicate
static std::atomic<bool> fbCompleteReportedSinceCommit{ true };

unsigned int CommonBridgeTemplate::commitWriteBuffer(bool side, unsigned int track) {
	// [DIAG] FNV-1a hash of the buffer, to tell repeated commits of the same data from new DMA writes
	unsigned int fbHash = 2166136261u;
	for (unsigned int i = 0; i < (m_currentWriteTrack.floppyBufferSizeBits >> 3); i++) { fbHash ^= m_currentWriteTrack.mfmBuffer[i]; fbHash *= 16777619u; }
	fbLog("WRIT", "commitWriteBuffer cyl %u side %d bits %u hash %08x startpos %d", track, side ? 1 : 0, m_currentWriteTrack.floppyBufferSizeBits, fbHash, m_currentWriteStartMfmPosition);

	// [FIX20] Opt-in (FLOPPYBRIDGE_DEDUPE=1): WinUAE (disk.cpp, DSKLEN "turbo" path, canTurboWrite()=true) commits the whole buffer
	// when the write DMA starts, then its normal DMA path collects the same words and commits them again when the DMA ends
	// (~1 track time later). Every track was physically written twice (bugs/009: same hash, startpos = end of the first DMA).
	// A real Amiga writes once. Skip an identical re-commit of the same track; WinUAE still gets its "write complete".
	static int fbDedupe = -1;
	static int fbLastCommitTrack = -1, fbLastCommitSide = -1;
	static unsigned int fbLastCommitBits = 0, fbLastCommitHash = 0;
	static std::chrono::steady_clock::time_point fbLastCommitTime;
	if (fbDedupe < 0) {
		const char* e = getenv("FLOPPYBRIDGE_DEDUPE");
		fbDedupe = (e && e[0] == '1') ? 1 : 0;
		fbLog("CONF", "[FIX20] skip identical re-commit of the same track (FLOPPYBRIDGE_DEDUPE) = %s", fbDedupe ? "ON" : "off");
	}
	if ((fbDedupe == 1) && (m_currentWriteTrack.floppyBufferSizeBits) && (m_currentWriteTrack.trackNumber == track) &&
		(m_currentWriteTrack.side == (side ? DiskSurface::dsUpper : DiskSurface::dsLower)) &&
		(fbLastCommitTrack == (int)track) && (fbLastCommitSide == (side ? 1 : 0)) && (fbLastCommitBits == m_currentWriteTrack.floppyBufferSizeBits) &&
		(fbLastCommitHash == fbHash) && (!fbCompleteReportedSinceCommit) && (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - fbLastCommitTime).count() < 2000)) {
		fbLastCommitTrack = -1;   // only one duplicate per write
		bool stillBusy;
		{
			std::lock_guard lock(m_pendingWriteLock);
			stillBusy = (fbHwWritesInFlight > 0) || (!m_pendingTrackWrites.empty()) || m_writeCompletePending;   // [FIX20b]
		}
		if (!stillBusy) {
			// the first write is finished and its completion may already have been consumed: report it again for this DMA
			std::lock_guard write_lock(m_writeLockCompleteFlag);
			m_writeComplete = true;
		}
		fbLog("WRIT", "  [FIX20] identical re-commit skipped (first write %s)", stillBusy ? "still in progress" : "already done");
		resetWriteBuffer();
		return maxMFMBitPosition();
	}
	gotoCylinder(track, side);

	// Prevent background reading while we're busy
	m_delayStreaming = true;
	m_delayStreamingStart = std::chrono::steady_clock::now();
	abortDiskReading();

	// If there was data?
	if ((m_currentWriteTrack.floppyBufferSizeBits) && (m_currentWriteTrack.trackNumber == track) && (m_currentWriteTrack.side == (side ? DiskSurface::dsUpper : DiskSurface::dsLower))) {
		// Roughly accurate	
		m_currentWriteTrack.writeFromIndex = (m_currentWriteStartMfmPosition <= 30) || (m_currentWriteStartMfmPosition >= maxMFMBitPosition() - 30);
		// [FIX7] In Normal/Turbo the emulated index is not aligned with the physical one, so "DMA started near the index" is
		// almost never true and a full-track write lands at a random place. Custom formatters (e.g. Cannon Fodder: a 112k-bit
		// write followed by a 98k-bit write) then leave a broken track. A full-track write is always safe from the index
		// (that is what Compatible does), at the cost of waiting up to one revolution.
		// [FIX14] FLOPPYBRIDGE_WRITEINDEX=0 turns FIX7 off (diagnostics: X-Copy/Workbench format verify in Normal)
		// [FIX15] FLOPPYBRIDGE_WRITEINDEX=2 = "smart" FIX7: only oversized custom-formatter writes (>= 105% of a nominal track,
		// e.g. Cannon Fodder 111984 bits, Lemmings 2 save 109040 bits) and a follow-up write on the same track within 2.5 s
		// (Cannon Fodder's second 98624-bit write) wait for the index. Normal-length writes (X-Copy 103760, trackdisk) start
		// immediately like the original code, so a format verify is not starved of data.
		static int fbWriteIndex = -1;
		if (fbWriteIndex < 0) {
			const char* e = getenv("FLOPPYBRIDGE_WRITEINDEX");
			const char* wc = getenv("FLOPPYBRIDGE_WRITECACHE");
			// [FIX21] default 3 = every full-track write in every mode starts at the index. The written data is served at once (FIX18),
			// so the wait no longer starves a verify. Without FIX18 the default stays 2 (FIX15). 1 = old FIX7, 0 = off
			fbWriteIndex = (e && (e[0] >= '0') && (e[0] <= '3')) ? (e[0] - '0') : ((wc && wc[0] == '0') ? 2 : 3);
			fbLog("CONF", "[FIX14/15/21] full-track writes from index (FLOPPYBRIDGE_WRITEINDEX) = %s", fbWriteIndex == 0 ? "OFF" : fbWriteIndex == 1 ? "ON (FIX7)" : fbWriteIndex == 2 ? "SMART (FIX15)" : "ALL (FIX21)");
		}
		static int fbLastIdxCyl = -1, fbLastIdxSide = -1;
		static std::chrono::steady_clock::time_point fbLastIdxTime;
		const bool fbFix7Mode = (m_bridgeMode != FloppyBridge::BridgeMode::bmCompatible) && (m_bridgeMode != FloppyBridge::BridgeMode::bmStalling);
		if (fbWriteIndex == 1 && fbFix7Mode &&
			(m_currentWriteTrack.floppyBufferSizeBits >= (maxMFMBitPosition() * 9) / 10)) m_currentWriteTrack.writeFromIndex = true;
		if (fbWriteIndex == 3) {
			const unsigned int nominal = (getDriveTypeID() == DriveTypeID::dti35HD) ? 200000 : 100000;
			if (m_currentWriteTrack.floppyBufferSizeBits >= (nominal * 9) / 10) m_currentWriteTrack.writeFromIndex = true;
		}
		if (fbWriteIndex == 2 && fbFix7Mode) {
			const unsigned int nominal = (getDriveTypeID() == DriveTypeID::dti35HD) ? 200000 : 100000;
			const bool oversized = m_currentWriteTrack.floppyBufferSizeBits >= (nominal * 105) / 100;
			const bool followUp = (fbLastIdxCyl == (int)track) && (fbLastIdxSide == (side ? 1 : 0)) &&
				(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - fbLastIdxTime).count() < 2500) &&
				(m_currentWriteTrack.floppyBufferSizeBits >= (nominal * 9) / 10);
			if (oversized || followUp) {
				m_currentWriteTrack.writeFromIndex = true;
				fbLastIdxCyl = (int)track; fbLastIdxSide = side ? 1 : 0; fbLastIdxTime = std::chrono::steady_clock::now();
			}
			fbLog("WRIT", "  [FIX15] oversized=%d followUp=%d", oversized ? 1 : 0, followUp ? 1 : 0);
		}
		fbLog("WRIT", "  start pos %d of %d bits -> fromIndex=%d", m_currentWriteStartMfmPosition, (int)maxMFMBitPosition(), m_currentWriteTrack.writeFromIndex ? 1 : 0);  // [FIX7-LOG]

		// [FIX16] (FLOPPYBRIDGE_SPLICEFIX) removed in release 2.1 - did not help (bugs/006).

		// Add a small amount of data to the end
		if (m_currentWriteTrack.floppyBufferSizeBits < (MFM_BUFFER_MAX_TRACK_LENGTH * 8) - 16) {
			m_currentWriteTrack.mfmBuffer[m_currentWriteTrack.floppyBufferSizeBits >> 3] = 0x55;
			m_currentWriteTrack.mfmBuffer[(m_currentWriteTrack.floppyBufferSizeBits >> 3) + 1] = 0x55;
			m_currentWriteTrack.floppyBufferSizeBits += 8;
		}

		{
			std::lock_guard lock(m_pendingWriteLock);
			m_currentWriteTrack.startMfmPosition = m_currentWriteStartMfmPosition;  // [FIX18]
			fbHwWritesInFlight++;   // [FIX20b]
			m_pendingTrackWrites.push_back(m_currentWriteTrack);
			fbLastCommitTrack = (int)track; fbLastCommitSide = side ? 1 : 0;  // [FIX20]
			fbLastCommitBits = m_currentWriteTrack.floppyBufferSizeBits - 8; fbLastCommitHash = fbHash; fbLastCommitTime = std::chrono::steady_clock::now(); fbCompleteReportedSinceCommit = false;
			m_writePending = true;
			queueCommand(QueueCommand::writeMFMData);
			{
				std::lock_guard lock2(m_switchBufferLock);

				// Prevent old data being read back by WinUAE
				MFMCaches* cache = &m_mfmRead[track][(int)m_floppySide];
				cache->current.ready = false;
				cache->last.ready = false;
				cache->next.ready = false;
				cache->startBitPatterns.valid = false;
			}
		}
	}

	resetWriteBuffer();

	return maxMFMBitPosition();
}

// Returns TRUE if commitWriteBuffer has been called but not written to disk yet
bool CommonBridgeTemplate::isWritePending() {
	return m_writePending;
}

// Returns TRUE if a write is no longer pending.  This should only return TRUE the first time, and then should reset
bool CommonBridgeTemplate::isWriteComplete() {
	std::lock_guard lock(m_writeLockCompleteFlag);

	bool ret = m_writeComplete;
	m_writeComplete = false;
	if (ret) { fbCompleteReportedSinceCommit = true; fbLog("WRIT", "  write complete reported to emulator"); }  // [DIAG] [FIX20]
	
	return ret;
}



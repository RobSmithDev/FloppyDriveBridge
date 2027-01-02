/* ArduinoFloppyReader (and writer) - Rotation Extractor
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

////////////////////////////////////////////////////////////////////////////////////////
// Class to manage finding *exact* disk revolutions                                   //
////////////////////////////////////////////////////////////////////////////////////////
//
// Purpose:
// The class attempts to guess where an exact disk revolution occurs, and then re-aligns
// it such that it starts at the index pulse.  This means we dont need to wait for an index
// pulse to work out a revolution of the disk.  The first time a disk is used we calculate
// the time of a single revolution and then use that as a guide to how long a revolution will
// take in the future.
//
// This isn't 100% perfect but does seem to work.

#include "RotationExtractor.h"
#include <cstring>
#include <algorithm>
#include <vector>

// [FIX22] How far (in MFM sequences) from the physical index the true start is searched
#define INDEX_NEAR_SEARCH 64
// [FIX23] How far (in MFM sequences) from the expected end of the revolution the join is searched (about 2% of a revolution)
#define OVERLAP_JOIN_SEARCH 768

RotationExtractor::RotationExtractor() : m_sequences(new MFMSequenceInfo[MAX_REVOLUTION_SEQUENCES]),
										 m_initialSequences(
											 new MFMSequenceInfo[OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER])
{
}
RotationExtractor::~RotationExtractor() {
	delete[] m_sequences;
	delete[] m_initialSequences;
}


// Finds the overlap between the start of the data and where we currently are.  The returned position is where the NEXT revolution starts
uint32_t RotationExtractor::getOverlapPosition(uint32_t& numberOfBadMatches) const {
	numberOfBadMatches = 0;

	// [FIX23] 1024 sequences are not enough inside repeating data (e.g. a zero filled sector): many positions match perfectly and
	// the first one found was used, so the revolution came out up to 100+ bits too long or short and the sector at the join was lost.
	// Compare everything we have after the end of the revolution instead. That is longer than a sector, so the match is unique.
	if (m_sequencePos > m_revolutionReadyAt + (OVERLAP_JOIN_SEARCH * 2) + OVERLAP_SEQUENCE_MATCHES) {
		const uint32_t length = m_sequencePos - m_revolutionReadyAt - OVERLAP_JOIN_SEARCH;
		uint32_t bestBad = 0xFFFFFFFF, bestStart = m_revolutionReadyAt;
		bool ambiguous = false;
		for (uint32_t distance = 0; distance <= OVERLAP_JOIN_SEARCH; distance++) {
			for (uint32_t side = 0; side < (distance ? 2U : 1U); side++) {
				if (side && (distance > m_revolutionReadyAt)) continue;
				const uint32_t start = side ? m_revolutionReadyAt - distance : m_revolutionReadyAt + distance;
				uint32_t bad = 0;
				for (uint32_t pos = 0; (pos < length) && (bad <= bestBad); pos++)
					if (m_sequences[pos].mfm != m_sequences[start + pos].mfm) bad++;
				if (bad < bestBad) {
					bestBad = bad;
					bestStart = start;
					ambiguous = false;
				}
				else if (bad == bestBad) ambiguous = true;
			}
		}
		// If it isn't clear where the join is then the caller falls back to using the index
		numberOfBadMatches = ambiguous ? OVERLAP_SEQUENCE_MATCHES : bestBad;
		return bestStart;
	}

	int bestScore = OVERLAP_SEQUENCE_MATCHES / 2;     // must have *some* kind of match to be worthy
	uint32_t bestScoreIndex = m_revolutionReadyAt;

	// Working back from the mid-point
	for (uint32_t midPoint = 0; midPoint < OVERLAP_SEQUENCE_MATCHES * (OVERLAP_EXTRA_BUFFER - 1); midPoint++) {

		// Count the number of matching sequences
		int scoreL = 0;
		int scoreR = 0;
		const int startPositionR = m_revolutionReadyAt + midPoint;
		const int startPositionL = m_revolutionReadyAt - midPoint;

		if (startPositionL + OVERLAP_SEQUENCE_MATCHES >= (int32_t)m_sequencePos) continue;
		if (startPositionR + OVERLAP_SEQUENCE_MATCHES >= (int32_t)m_sequencePos) {
			if (startPositionL >= 0) {
				for (uint32_t pos = 0; pos < OVERLAP_SEQUENCE_MATCHES; pos++) {
					if (m_indexSequence.sequences[pos] == m_sequences[startPositionL + pos].mfm) scoreL++;
				}
			}
			else continue;
		}
		else {
			if (startPositionL >= 0) {
				for (uint32_t pos = 0; pos < OVERLAP_SEQUENCE_MATCHES; pos++) {
					if (m_sequences[pos].mfm == m_sequences[startPositionR + pos].mfm) scoreR++;
					if (m_sequences[pos].mfm == m_sequences[startPositionL + pos].mfm) scoreL++;
				}
			}
			else {
			for (uint32_t pos = 0; pos < OVERLAP_SEQUENCE_MATCHES; pos++) {
					if (m_sequences[pos].mfm == m_sequences[startPositionR + pos].mfm) scoreR++;
				}
			}
		}

		// A perfect score short-circuits the rest of the loop		
		if (scoreL > bestScore) {
			bestScore = scoreL;
			bestScoreIndex = startPositionL;
		}
		if (scoreR > bestScore) {
			bestScore = scoreR;
			bestScoreIndex = startPositionR;
		}

		if (bestScore == OVERLAP_SEQUENCE_MATCHES) return bestScoreIndex;
	}

	// If we got here then there wasn't a perfect match.  This would only happen if:
	// 1. The drive speed is broken!
	// 2. The overlap is unformatted, in which case it doesn't really matter anyway
	// 3. The disk/head is damaged or dirty, so then there's no hope anyway

	numberOfBadMatches = OVERLAP_SEQUENCE_MATCHES - bestScore;

	return bestScoreIndex;
}

// [FIX26] Compares as bits, not as sequences: at the place where a write ended one pulse more or less may be seen each time. That moves all
// sequences after it by one, but hardly changes the number of bits.
// Even the number of bits can change by one or two there, so the data may 'slip' while comparing, which costs points. Without this the best
// match was a place 2-5 bits away, where the long gap after the end of the write fitted better, and the sector on the index lost those bits (bugs/023).
// 'length' is the size of the revolution that starts at 'base' and is treated as a circle. 0 = not a circle, only data up to m_sequencePos is used
int32_t RotationExtractor::findNearby(const MFMSequence* wanted, uint32_t wantedLength, const uint32_t base, const uint32_t length, const uint32_t expected, bool& found) const {
	found = false;
	const int32_t radius = INDEX_NEAR_SEARCH;
	if (length ? (length <= (uint32_t)radius * 2) : ((expected < (uint32_t)radius) || (expected + radius >= m_sequencePos))) return 0;

	const auto addBits = [](std::vector<uint8_t>& bits, const MFMSequence mfm) {
		const int zeros = mfm == MFMSequence::mfm000 ? 3 : (int)mfm;
		bits.insert(bits.end(), zeros, 0);
		if (mfm != MFMSequence::mfm000) bits.push_back(1);
	};

	std::vector<uint8_t> want, have;
	want.reserve(wantedLength * 4);
	for (uint32_t pos = 0; pos < wantedLength; pos++) addBits(want, wanted[pos]);

	// Everything that could be needed, and at which bit each of the possible places starts
	std::vector<uint32_t> placeStart;
	const uint32_t total = wantedLength + (radius * 2);
	have.reserve(total * 4);
	for (uint32_t pos = 0; pos < total; pos++) {
		if (pos <= (uint32_t)radius * 2) placeStart.push_back((uint32_t)have.size());
		if (length) addBits(have, m_sequences[base + ((expected - base + length - radius + pos) % length)].mfm);
		else {
			if (expected - radius + pos >= m_sequencePos) break;
			addBits(have, m_sequences[expected - radius + pos].mfm);
		}
	}
	if ((placeStart.size() <= (size_t)radius * 2) || (have.size() <= placeStart.back())) return 0;
	const uint32_t compare = (uint32_t)std::min<size_t>(want.size(), have.size() - placeStart.back());
	if (compare < 2048) return 0;

	// Data as 64 bit words: 'wantWords' one after another, 'haveWords' starting at every bit
	const uint32_t words = compare / 64;
	std::vector<uint64_t> wantWords(words), haveWords(have.size());
	for (uint32_t pos = 0; pos < words * 64; pos++) wantWords[pos / 64] = (wantWords[pos / 64] << 1) | want[pos];
	uint64_t window = 0;
	for (uint32_t pos = 0; pos < have.size(); pos++) {
		window = (window << 1) | have[pos];
		if (pos >= 63) haveWords[pos - 63] = window;
	}
	const auto countBits = [](uint64_t v) -> uint32_t {
		v = v - ((v >> 1) & 0x5555555555555555ULL);
		v = (v & 0x3333333333333333ULL) + ((v >> 2) & 0x3333333333333333ULL);
		return (uint32_t)((((v + (v >> 4)) & 0x0F0F0F0F0F0F0F0FULL) * 0x0101010101010101ULL) >> 56);
	};

	const int32_t maxSlip = 4;               // bits, in each direction
	const uint32_t slipCost = 16;            // for each bit
	uint32_t bestCost = compare / 8;         // data in the wrong place differs in about 40% of the bits
	int32_t best = 0;
	for (int32_t distance = 0; distance <= radius; distance++) {
		for (int32_t side = 0; side < (distance ? 2 : 1); side++) {
			const int32_t offset = side ? -distance : distance;
			const int32_t start = (int32_t)placeStart[offset + radius];
			uint32_t cost[(maxSlip * 2) + 1];
			for (int32_t slip = -maxSlip; slip <= maxSlip; slip++) cost[slip + maxSlip] = slip ? 0x00FFFFFF : (uint32_t)distance / 4;
			for (uint32_t word = 0; word < words; word++) {
				// It may slip before each word
				for (int32_t s = 1; s <= maxSlip * 2; s++) cost[s] = std::min(cost[s], cost[s - 1] + slipCost);
				for (int32_t s = (maxSlip * 2) - 1; s >= 0; s--) cost[s] = std::min(cost[s], cost[s + 1] + slipCost);
				uint32_t lowest = 0xFFFFFFFF;
				for (int32_t s = 0; s <= maxSlip * 2; s++) {
					const int32_t from = start + (int32_t)(word * 64) + s - maxSlip;
					if ((from >= 0) && (from + 64 <= (int32_t)have.size())) cost[s] += countBits(wantWords[word] ^ haveWords[from]);
					else cost[s] += 64;
					lowest = std::min(lowest, cost[s]);
				}
				if (lowest >= bestCost) break;
			}
			const uint32_t total = *std::min_element(cost, cost + (maxSlip * 2) + 1);
			if (total < bestCost) {
				bestCost = total;
				best = offset;
				found = true;
			}
		}
	}
	return best;
}

// Finds the true start position of the INDEX pulse based on previous revolutions, so that all revolutions of a track start at the same bit.
// [FIX26] This used to search up to 5120 sequences away from the index if there was no good match next to it. In index mode that cut
// thousands of bits off the revolution (94114 instead of 101056) when the index came just after the start of the read, as the data just before
// it was not there to be matched. A game that updated the track then lost a sector (bugs/022).
uint32_t RotationExtractor::getTrueIndexPosition(const uint32_t base, const uint32_t length, const uint32_t physicalIndex) {
	if (!length) return base;
	const uint32_t index = base + ((physicalIndex - base) % length);

	if (m_indexSequence.valid) {
		bool found;
		const int32_t offset = findNearby(m_indexSequence.sequences, OVERLAP_SEQUENCE_MATCHES_INDEXMODE, base, length, index, found);
		if (found) return base + ((index - base + length + offset) % length);
	}

	// First time, or the data at the index isn't what it was: trust the physical index and remember what is there now
	m_indexSequence.valid = true;
	for (uint32_t pos = 0; pos < OVERLAP_SEQUENCE_MATCHES_INDEXMODE; pos++)
		m_indexSequence.sequences[pos] = m_sequences[base + ((index - base + pos) % length)].mfm;
	return index;
}

// Write a bit into the stream
inline void writeStreamBit(RotationExtractor::MFMSample* output, uint32_t& pos, uint32_t& bit, bool value, const unsigned short valuespeed, const uint32_t maxLength) {
	if (pos >= maxLength) return;

	output[pos].mfmData <<= 1;
	if (value) output[pos].mfmData |= 1;

#ifdef OUTPUT_TIME_IN_NS
	output[pos].bittime[7 - bit] = valuespeed;
#else
#ifdef HIGH_RESOLUTION_MODE
	output[pos].speed[7 - bit] = valuespeed;
#else
	if (bit == 0) output[pos].speed = valuespeed; else  output[pos].speed += valuespeed;
#endif
#endif

	bit++;
	if (bit >= 8) {
#ifndef OUTPUT_TIME_IN_NS
#ifndef HIGH_RESOLUTION_MODE
		output[pos].speed /= 8;
#endif
#endif
		pos++;
		bit = 0;
	}
}

// Submit a single sequence to the list
void RotationExtractor::submitSequence(const MFMSequenceInfo& sequence, const bool isIndex, const bool discardEarlySamples) {
	// we reject the first 20uSec of data.  Makes things so much more stable
	if (discardEarlySamples) {
		m_timeReceived += sequence.timeNS;
		if (m_timeReceived < 20000) return;
	}

	// And stop if we have too much.  Shouldn't happen
	if (m_sequencePos >= MAX_REVOLUTION_SEQUENCES) 
		return;

	// See if we can calculate the time it takes to get a single revolution from the disk
	if ((m_revolutionTime == 0) && (!m_useIndex) && (!m_useSimpleMode)) {
		if (isIndex) {
			if (m_sequenceIndex == INDEX_NOT_FOUND) m_sequenceIndex = 0; else m_nextSequenceIndex = m_sequencePos;
		}

		if (m_sequenceIndex != INDEX_NOT_FOUND) {
			// Store the sequence only if we found the first index
			m_sequences[m_sequencePos++] = sequence;
			m_currentTime += sequence.timeNS;

			if (m_nextSequenceIndex == INDEX_NOT_FOUND)
				m_revolutionTimeCounting += sequence.timeNS;
			else {
				m_revolutionTime = m_revolutionTimeCounting;

				// Set the nearly complete marker to be at 90%.  That would only need approx another 20ms to complete
				m_revolutionTimeNearlyComplete = (uint32_t)(m_revolutionTime * 0.9f);
			}
		}
		return;
	}

	// Handle index search
	if (isIndex) {
		if (m_sequenceIndex == INDEX_NOT_FOUND) {
			m_sequenceIndex = m_sequencePos;
		}
		else {
			m_nextSequenceIndex = m_sequencePos;
		}
	}

	// Do different things depending on the mode in use
	if (m_useIndex) {
		if (m_sequenceIndex == INDEX_NOT_FOUND) {
			// Store the data in the circular buffer
			m_initialSequences[m_initialSequencesWritePos] = sequence;
			m_initialSequencesWritePos = (m_initialSequencesWritePos + 1) % (OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER);
			if (m_initialSequencesLength < OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER) m_initialSequencesLength++;
			m_revolutionReady = false;
		}
		else {
			// Was the FIRST index detected?
			if ((isIndex) && (m_nextSequenceIndex == INDEX_NOT_FOUND) && (m_initialSequencesLength == OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER)) {
				// Ok, shunt the buffer we have onto the output, this is a short buffer of samples collected before INDEX was detected.
				m_sequencePos = m_initialSequencesLength;
				m_sequenceIndex = m_initialSequencesLength;

				// Go through all of them
				while (m_initialSequencesLength) {
					// Wind back one
					m_initialSequencesLength--;
					// Handle wrap-around buffer
					if (m_initialSequencesWritePos == 0) m_initialSequencesWritePos = (OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER) - 1; else m_initialSequencesWritePos--;
					// Save it
					m_sequences[m_initialSequencesLength] = m_initialSequences[m_initialSequencesWritePos];
				}
				m_initialSequencesLength = 0;
			}

			// Store as normal
			m_sequences[m_sequencePos++] = sequence;

			// Check if ready
			if (m_nextSequenceIndex != INDEX_NOT_FOUND) {
				if (m_sequencePos > m_nextSequenceIndex + (OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER)) {
					m_revolutionReadyAt = m_nextSequenceIndex;
					m_revolutionReady = true;
				}
			}
		}
	}
	else {
		m_sequences[m_sequencePos++] = sequence;
		m_currentTime += (uint32_t)sequence.timeNS;

		// This is a sneaky check-ahead for a full rotation, like a virtual index marker
		if (m_currentTime >= m_revolutionTime) {
			if (m_revolutionReadyAt == INDEX_NOT_FOUND) 
				m_revolutionReadyAt = m_sequencePos; 
			else
				if (m_sequencePos > m_revolutionReadyAt + (OVERLAP_SEQUENCE_MATCHES * OVERLAP_EXTRA_BUFFER))
					m_revolutionReady = true;
		}
	}
}


// Reset this back to "empty"
void RotationExtractor::reset(bool isHD) {
	m_indexSequence.valid = false;
	m_revolutionReadyAt = INDEX_NOT_FOUND;
	m_sequencePos = 0;
	m_sequenceIndex = INDEX_NOT_FOUND;
	m_nextSequenceIndex = INDEX_NOT_FOUND;
	m_currentTime = 0;
	m_revolutionReady = false;
	m_initialSequencesLength = 0;
	m_initialSequencesWritePos = 0;
	m_timeReceived = 0;
	m_isHD = isHD;
}

// Extracts a single rotation and updates the buffer to remove it.  Returns FALSE if no rotation is available
bool RotationExtractor::extractRotation(MFMSample* output, uint32_t& outputBits, const uint32_t maxBufferSizeBytes, const bool usePLLTime) {
	// Step 0: check if we're possibly ready
	if (!canExtract()) return false;

	if (m_useIndex) {
		if (m_sequenceIndex == INDEX_NOT_FOUND) 
			return false;
		if (m_nextSequenceIndex == INDEX_NOT_FOUND) 
			return false;
		if (m_sequenceIndex > m_nextSequenceIndex) {
			uint32_t s = m_sequenceIndex;
			m_sequenceIndex = m_nextSequenceIndex;
			m_nextSequenceIndex = s;
		}

		// [FIX26] Step 1: The two index pulses jitter by a few bits, so find where the data really starts to repeat
		const uint32_t revolutionStart = m_sequenceIndex;
		uint32_t nextRevolutionStart = m_nextSequenceIndex;
		uint32_t firstSample = revolutionStart;
		if (!m_useSimpleMode) {
			const uint32_t available = std::min<uint32_t>(m_sequencePos - m_nextSequenceIndex, m_nextSequenceIndex - m_sequenceIndex);
			std::vector<MFMSequence> start(std::min<uint32_t>(available, OVERLAP_SEQUENCE_MATCHES_INDEXMODE));
			for (uint32_t pos = 0; pos < start.size(); pos++) start[pos] = m_sequences[revolutionStart + pos].mfm;
			bool found;
			const int32_t offset = findNearby(start.data(), (uint32_t)start.size(), 0, 0, m_nextSequenceIndex, found);
			if (found) nextRevolutionStart += offset;

			// Step 2: now we have exactly one revolution, a circle. Find where on it the previous revolutions started
			firstSample = getTrueIndexPosition(revolutionStart, nextRevolutionStart - revolutionStart, m_sequenceIndex);
		}

		// Markers
		uint32_t outputStreamPos = 0;
		uint32_t outputStreamBit = 0;
		uint32_t totalSamples = nextRevolutionStart - revolutionStart;
		// Work out revolution time anyway
		uint32_t rTime = 0;

		// Step 3: output.  Data goes from revolutionStart to nextRevolutionStart-1, but we need to output from firstSample
		for (uint32_t pos = 0; pos < totalSamples; pos++) {
			const MFMSequenceInfo& sequence = m_sequences[revolutionStart + ((pos + firstSample - revolutionStart) % totalSamples)];
			rTime += sequence.timeNS;
			
#ifdef OUTPUT_TIME_IN_NS
			const uint32_t bitTime = (usePLLTime ? sequence.pllTimeNS : sequence.timeNS) / ((sequence.mfm == MFMSequence::mfm000) ? 3 : (uint32_t)sequence.mfm + 1);

			// And write the output stream
			uint32_t bitsToWrite = (uint32_t)sequence.mfm;
			if (bitsToWrite > 3)
				bitsToWrite = 3;
			for (uint32_t s = 0; s < bitsToWrite; s++)
				writeStreamBit(output, outputStreamPos, outputStreamBit, false, bitTime, maxBufferSizeBytes);
			if (sequence.mfm != MFMSequence::mfm000)
				writeStreamBit(output, outputStreamPos, outputStreamBit, true, bitTime, maxBufferSizeBytes);
#else
			// [FIX24] mfm01 is 2 bits, mfm001 is 3 bits... so it's +1 (was +2, which made the speed depend on the data: 67% to 80%)
			const uint32_t speed = ((uint32_t)(usePLLTime ? sequence.pllTimeNS : sequence.timeNS) * 100) / (((sequence.mfm == MFMSequence::mfm000) ? 3 : (uint32_t)sequence.mfm + 1) * 2000);

			// And write the output stream
			uint32_t bitsToWrite = (uint32_t)sequence.mfm;
			if (bitsToWrite > 3) 
				bitsToWrite = 3;
			for (uint32_t s = 0; s < bitsToWrite; s++)
				writeStreamBit(output, outputStreamPos, outputStreamBit, false, speed, maxBufferSizeBytes);
			if (sequence.mfm != MFMSequence::mfm000)
				writeStreamBit(output, outputStreamPos, outputStreamBit, true, speed, maxBufferSizeBytes);
#endif
		}
		// Need to shift the last ones onto place
		if (outputStreamBit && (outputStreamPos < maxBufferSizeBytes)) {
			output[outputStreamPos].mfmData <<= (8 - outputStreamBit);
#ifndef OUTPUT_TIME_IN_NS
#ifndef HIGH_RESOLUTION_MODE
			output[outputStreamPos].speed /= outputStreamBit;
#endif
#endif
		}
		if (m_revolutionTime == 0) {
			m_revolutionTime = rTime;
			m_revolutionTimeNearlyComplete = (uint32_t)(m_revolutionTime * 0.9f);
		}
		m_timeReceived -= rTime;

		// Calculate how much we wrote
		outputBits = (outputStreamPos * 8) + outputStreamBit;

		// Now shift the remaining data so that the next revolution starts at 0
		for (uint32_t pos = 0; pos < m_sequencePos - nextRevolutionStart; pos++)
			m_sequences[pos] = m_sequences[(pos + nextRevolutionStart) % m_sequencePos];

		// And mark it
		if (m_nextSequenceIndex > nextRevolutionStart) m_sequenceIndex = m_nextSequenceIndex - nextRevolutionStart; else m_sequenceIndex = 0;
		m_nextSequenceIndex = INDEX_NOT_FOUND;

		// And account for the shift
		if (nextRevolutionStart > m_sequencePos) // this IF shouldn't be needed
			m_sequencePos = 0;
		else  m_sequencePos -= nextRevolutionStart;
	}
	else {

		// Step 1: Find the overlap between the start of the data and the end of the data
		uint32_t numBadValues = 0;

		uint32_t nextRevolutionStart = getOverlapPosition(numBadValues);
		if (nextRevolutionStart < 1) 
			return false;

		// If the overlap is poor, switch to overlap detection using the indexes - if this is in the GAP its ok, but there's no way to tell
		if (numBadValues >= MAX_BAD_VALUES_BEFORE_SWITCH) {
			m_useIndex = true;
			if (m_nextSequenceIndex == INDEX_NOT_FOUND) m_revolutionReady = false;
			m_initialSequencesLength = 0;
			return false;
		}

		// Step 2: wind it back to the INDEX position
		uint32_t indexPosition = getTrueIndexPosition(0, nextRevolutionStart, m_sequenceIndex == INDEX_NOT_FOUND ? 0 : m_sequenceIndex);

		// This shouldn't be needed
		if (nextRevolutionStart > m_sequencePos) nextRevolutionStart = m_sequencePos;

		// Markers
		uint32_t outputStreamPos = 0;
		uint32_t outputStreamBit = 0;

		// Step 3: output.  Data goes from 0 to nextRevolutionStart-1, but we need to output from indexPosition
		for (uint32_t pos = 0; pos < nextRevolutionStart; pos++) {
			const MFMSequenceInfo& sequence = m_sequences[(pos + indexPosition) % nextRevolutionStart];
			m_currentTime -= (uint32_t)sequence.timeNS;
			m_timeReceived -= (uint32_t)sequence.timeNS;

#ifdef OUTPUT_TIME_IN_NS
			const uint32_t bitTime = (usePLLTime ? sequence.pllTimeNS : sequence.timeNS) / ((sequence.mfm == MFMSequence::mfm000) ? 3 : (uint32_t)sequence.mfm + 1);

			// And write the output stream
			uint32_t bitsToWrite = (uint32_t)sequence.mfm;
			if (bitsToWrite > 3) bitsToWrite = 3;
			for (uint32_t s = 0; s < bitsToWrite; s++)
				writeStreamBit(output, outputStreamPos, outputStreamBit, false, bitTime, maxBufferSizeBytes);
			if (sequence.mfm != MFMSequence::mfm000)
				writeStreamBit(output, outputStreamPos, outputStreamBit, true, bitTime, maxBufferSizeBytes);

#else
			// [FIX24] mfm01 is 2 bits, mfm001 is 3 bits... so it's +1 (was +2, which made the speed depend on the data: 67% to 80%)
			const uint32_t speed = ((uint32_t)(usePLLTime ? sequence.pllTimeNS : sequence.timeNS) * 100) / (((sequence.mfm == MFMSequence::mfm000) ? 3 : (uint32_t)sequence.mfm + 1) * 2000);

			// And write the output stream
			uint32_t bitsToWrite = (uint32_t)sequence.mfm;
			if (bitsToWrite > 3) bitsToWrite = 3;
			for (uint32_t s = 0; s < bitsToWrite; s++)
				writeStreamBit(output, outputStreamPos, outputStreamBit, false, speed, maxBufferSizeBytes);
			if (sequence.mfm != MFMSequence::mfm000)
				writeStreamBit(output, outputStreamPos, outputStreamBit, true, speed, maxBufferSizeBytes);
#endif
		}
		// Need to shift the last ones onto place
		if (outputStreamBit && (outputStreamPos < maxBufferSizeBytes)) {
			output[outputStreamPos].mfmData <<= (8 - outputStreamBit);
#ifndef OUTPUT_TIME_IN_NS
#ifndef HIGH_RESOLUTION_MODE
			output[outputStreamPos].speed /= outputStreamBit;
#endif
#endif
		}

		// Calculate how much we wrote
		outputBits = (outputStreamPos * 8) + outputStreamBit;

		// Now it's extracted we need to remove it.  First. Shift or reset the index marker
		if ((m_nextSequenceIndex != INDEX_NOT_FOUND) && (m_nextSequenceIndex >= nextRevolutionStart)) m_sequenceIndex = m_nextSequenceIndex - nextRevolutionStart; else m_sequenceIndex = INDEX_NOT_FOUND;
		m_nextSequenceIndex = INDEX_NOT_FOUND;

		// Now shift the remaining data
		for (uint32_t pos = 0; pos < m_sequencePos - nextRevolutionStart; pos++)
			m_sequences[pos] = m_sequences[pos + nextRevolutionStart];

		// And account for the shift
		m_sequencePos -= nextRevolutionStart;
	}

	m_revolutionReadyAt = INDEX_NOT_FOUND;
	m_revolutionReady = false;
	m_initialSequencesLength = 0;
	m_initialSequencesWritePos = 0;

	// and success!
	return true;
}


// Reset this back to "empty"
void LinearExtractor::reset(bool isHD) {
	m_totalTime = 0;
	m_currentPosition = m_outputBuffer;
	m_outputStreamPos = 0;
	m_outputStreamBit = 0;
}

// Set where the data should be saved to
void LinearExtractor::setOutputBuffer(void* outputBuffer, const uint32_t bufferSizeInBytes) {
	m_outputBuffer = (uint8_t*)outputBuffer;
	reset(false);
	m_totalSize = bufferSizeInBytes;
}

// Write a 0 or 1 to the bit stream
inline void LinearExtractor::writeLinearBit(const bool value) {
	if (!m_currentPosition) return;
	(*m_currentPosition) <<= 1;
	if (value) *m_currentPosition |= 1; 
	m_outputStreamBit++;
	if (m_outputStreamBit >= 8) {
		m_outputStreamBit = 0;
		m_outputStreamPos++;
		if (m_outputStreamPos >= m_totalSize)
			m_currentPosition = nullptr;
		else m_currentPosition++;
	}
}

// Copies the supplied buffer directly in
void LinearExtractor::copyToBuffer(void* data, const uint32_t dataSize) {
	uint32_t amountToCopy = dataSize;
	if (amountToCopy > m_totalSize) amountToCopy = m_totalSize;
	if (!m_outputBuffer) return;
	if (!data) return;
#ifdef _WIN32
	memcpy_s(m_outputBuffer, m_totalSize, data, amountToCopy);
#else
	memcpy(m_outputBuffer, data, amountToCopy);
#endif
	m_outputStreamPos = dataSize;
	m_outputStreamBit = 0;
	m_currentPosition = nullptr;
}


// Submit a single sequence to the list - abstract function
void LinearExtractor::submitSequence(const MFMSequenceInfo& sequence, bool isIndex, bool discardEarlySamples) {
	if (!m_currentPosition) return;

	m_totalTime += sequence.timeNS;

	// And write the output stream
	uint32_t bitsToWrite = (uint32_t)sequence.mfm;
	if (bitsToWrite > 3) bitsToWrite = 3;
	for (uint32_t s = 0; s < bitsToWrite; s++) writeLinearBit(false);
	if (sequence.mfm != MFMSequence::mfm000) writeLinearBit(true);
}

// Finalise the buffer (shifting the bits for the current byte into place) and returns the total number of bits received
uint32_t LinearExtractor::finaliseAndGetNumBits() {
	// Shift the remaining bits into place
	if (m_outputStreamBit && m_currentPosition) {
		(*m_currentPosition) <<= 8 - m_outputStreamBit;
		m_currentPosition = nullptr;
	}
	return (m_outputStreamPos * 8) + m_outputStreamBit;
}
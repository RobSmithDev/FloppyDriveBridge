#pragma once
/* Joining a written track with the real one
*
* Part of FloppyBridge-ICM, a modified version of FloppyBridge by Robert Smith (@RobSmithDev)
* https://github.com/szkrawcz/FloppyBridge-ICM
*
* This file is multi-licensed under the terms of the Mozilla Public
* License Version 2.0 as published by Mozilla Corporation and the
* GNU General Public License, version 2 or later, as published by the
* Free Software Foundation.
*
* MPL2: https://www.mozilla.org/en-US/MPL/2.0/
* GPL2: https://www.gnu.org/licenses/old-licenses/gpl-2.0.en.html
*/

// [FIX25] Seamless hand-over from our copy of a written track (FIX18) to the first real revolution read back from the disk.
//
// A full-track write is longer than one revolution, so its end lies on top of its own start: one sector crosses the index.
// The copy (e.g. 101400 bits) and the real revolution (e.g. 101046 bits) differ in length, so changing from one to the other
// at the index repeated or lost a few hundred bits inside that sector. A game that read the track at that moment wrote the
// damaged sector back (bugs/021). Instead, one joined revolution is served in between: it starts with the copy (which
// continues correctly over the index) and changes to the real data at a place where both hold the same bits.

// copy      : samples of the served copy, copyBits long. Becomes the joined revolution (only if a joint was found)
// real      : samples of the real revolution, realBits long
// tailBits  : how many bits of the write ran past the index
// maxBits   : size of the 'copy' buffer in bits
// Returns the length of the joined revolution in bits, or 0 if no joint was found ('copy' is then unchanged)
template<typename SampleT> static int joinWrittenCopyToReal(SampleT* copy, const int copyBits, const SampleT* real, const int realBits, const int tailBits, const int maxBits) {
	const int window = 256;      // this many bits must be the same on both sides of the joint
	const int maxShift = 64;     // the real data may sit a few bits earlier or later than in the copy
	const auto bitAt = [](const SampleT* data, const int pos) { return (data[pos >> 3].mfmData >> (7 - (pos & 7))) & 1; };

	const int first = ((tailBits + maxShift + 7) / 8) * 8;
	const int last = (copyBits < realBits ? copyBits : realBits) - window - maxShift;
	for (int start = first; start < last; start += 64) {
		for (int n = 0; n <= maxShift * 2; n++) {
			const int shift = (n & 1) ? ((n + 1) / 2) : -(n / 2);   // 0, 1, -1, 2, -2, ...
			int i = 0;
			while ((i < window) && (bitAt(copy, start + i) == bitAt(real, start + i + shift))) i++;
			if (i < window) continue;

			const int joint = start + (window / 2);     // a multiple of 8
			const int length = realBits - shift;
			if (length > maxBits) return 0;
			for (int pos = joint; pos < length; pos += 8) {
				SampleT sample = real[(pos + shift) >> 3];   // speed information
				sample.mfmData = 0;
				for (int b = 0; (b < 8) && (pos + b < length); b++)
					if (bitAt(real, pos + b + shift)) sample.mfmData |= (unsigned char)(0x80 >> b);
				copy[pos >> 3] = sample;
			}
			return length;
		}
	}
	return 0;
}

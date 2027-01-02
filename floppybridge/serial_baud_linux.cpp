/* Special baud rates on Linux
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

/* [FIX5-S2a] Arbitrary baud rate on Linux (termios2 / BOTHER).
 * Kept in its own file because <asm/termbits.h> clashes with <termios.h>.
 * Used to send the Greaseweazle "ClearComms" signal (baud 10000). */
#if defined(__linux__)
#include <asm/termbits.h>
#include <sys/ioctl.h>

extern "C" int fbLinuxSetCustomBaud(int fd, unsigned int baud) {
	struct termios2 t;
	if (ioctl(fd, TCGETS2, &t) < 0) return -1;
	t.c_cflag &= ~CBAUD;
	t.c_cflag |= BOTHER;
	t.c_ispeed = baud;
	t.c_ospeed = baud;
	if (ioctl(fd, TCSETS2, &t) < 0) return -1;
	return 0;
}
#endif

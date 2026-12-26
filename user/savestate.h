/*
    Adrenaline
    Copyright (C) 2016-2018, TheFloW
    Copyright (C) 2026 shoui520

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef __SAVESTATE_H__
#define __SAVESTATE_H__

#include "../adrenaline_vita.h"

// Set while the console reports a state that could not be saved or loaded
extern volatile int savestate_failed;

/*
 * Both run while the PSP side is suspended and spins outside of its main RAM.
 * They return 0, or a negative error. A state that fails its checks leaves RAM untouched.
 */
int SaveState(SceAdrenaline *adrenaline);
int LoadState(SceAdrenaline *adrenaline);

#endif

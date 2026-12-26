/*
    Adrenaline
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

/*
 * ePSP-side GE, Display & DMAC intercept bridge for Vita SceGxm 960x544.
 */

#ifndef GE_BRIDGE_H
#define GE_BRIDGE_H

#include <pspsdk.h>

void initGeBridge(void);
void patchGeBridgeModules(SceModule *mod);

#endif /* GE_BRIDGE_H */

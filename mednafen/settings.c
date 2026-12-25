/* Mednafen - Multi-system Emulator
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include <stdint.h>
#include "settings.h"

/* Owner profile written into the internal EEPROM at game load;
 * populated from core options / frontend username by the
 * libretro layer before MDFNI_LoadGame(). Defaults match
 * upstream mednafen's setting defaults. */
uint32_t setting_wswan_byear    = 1989;
uint32_t setting_wswan_bmonth   = 6;
uint32_t setting_wswan_bday     = 23;
uint32_t setting_wswan_sex      = 2; /* female */
uint32_t setting_wswan_blood    = 3; /* O */
uint32_t setting_wswan_language = 1; /* english */
char setting_wswan_name[17]     = "Mednafen";

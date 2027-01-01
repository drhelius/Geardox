/*
 * Geardox - MS-DOS PC/AT Emulator
 * Copyright (C) 2026  Ignacio Sanchez

 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.

 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see http://www.gnu.org/licenses/
 *
 */

#ifndef EMU_SERIAL_H
#define EMU_SERIAL_H

#include "geardox.h"

#ifdef EMU_SERIAL_IMPORT
    #define EXTERN
#else
    #define EXTERN extern
#endif

struct Serial_Queue_Status;

EXTERN void emu_serial_init(void);
EXTERN void emu_serial_destroy(void);
EXTERN void emu_serial_update(void);
EXTERN void emu_serial_begin_frame(void);
EXTERN void emu_serial_end_frame(void);
EXTERN void emu_serial_set_command_line(int port, const char* device);
EXTERN void emu_serial_set_device(int port, const char* device);
EXTERN void emu_serial_connect(int port);
EXTERN void emu_serial_disconnect(int port);
EXTERN const char* emu_serial_get_device(int port);
EXTERN bool emu_serial_is_waiting(int port);
EXTERN bool emu_serial_is_attached(int port);
EXTERN bool emu_serial_is_active(void);
EXTERN bool emu_serial_is_busy(void);
EXTERN bool emu_serial_get_status(int port, Serial_Queue_Status* status);
EXTERN void emu_serial_get_status_text(int port, char* text, int size);

#undef EMU_SERIAL_IMPORT
#undef EXTERN
#endif /* EMU_SERIAL_H */

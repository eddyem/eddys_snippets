/*
 * This file is part of the modbus_param project.
 * Copyright 2025 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "dictionary.h"

bool  open_modbus(const char *path, const char *format, int baudrate);
void close_modbus();
bool  set_slave(int ID);
int  get_slave();

bool read_coils(int nbytes, uint8_t *dest);
bool read_inputs(int nbytes, uint8_t *dest);
bool write_coils(int nbytes, const uint8_t *src);
bool write_coil(int index, int value);

bool read_entry(dicentry_t *entry);
bool write_entry(dicentry_t *entry);
int write_regval(char **regval);
int write_codeval(char **codeval);

void read_registers(int **addresses);
void read_keycodes(char **keycodes);

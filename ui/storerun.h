/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef DISKOS_STORERUN_H
#define DISKOS_STORERUN_H
/* First thing in main(): started as the App Store (storewire.h) this runs it and returns 1 with the exit status. */
int storerun_dispatch(char **argv, int *status);
#endif

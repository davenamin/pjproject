/*
 * Copyright (C) 2026 Teluu Inc. (http://www.teluu.com)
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
#include <string.h>

#include "pico_app.h"

#define MAX_ARGS    20

/* main() of pjlib-test, renamed by the build */
int pjlib_test_main(int argc, char *argv[]);

/* Unless told otherwise, run the tests in the app task: its stack is sized
 * for them, while worker threads get the small default stack.
 */
int app_main(int argc, char *argv[])
{
    char *args[MAX_ARGS + 3];
    int i;

    for (i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "-w", 2) == 0)
            return pjlib_test_main(argc, argv);
    }
    if (argc > MAX_ARGS)
        return pjlib_test_main(argc, argv);

    args[0] = argv[0];
    args[1] = "-w";
    args[2] = "0";
    for (i = 1; i < argc; ++i)
        args[i + 2] = argv[i];
    args[argc + 2] = NULL;

    return pjlib_test_main(argc + 2, args);
}

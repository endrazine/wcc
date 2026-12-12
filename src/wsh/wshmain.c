/**
*
* Witchcraft Compiler Collection
*
* Author: Jonathan Brossard - endrazine@gmail.com
*
*******************************************************************************
* The MIT License (MIT)
* Copyright (c) 2016-2026 Jonathan Brossard
*
* Permission is hereby granted, free of charge, to any person obtaining a copy
* of this software and associated documentation files (the "Software"), to deal
* in the Software without restriction, including without limitation the rights
* to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
* copies of the Software, and to permit persons to whom the Software is
* furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
* AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
* OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
* SOFTWARE.
*******************************************************************************
*
*/

#include <libwitch/wsh.h>

/* POSIX environment pointer: glibc declares it in <unistd.h> under _GNU_SOURCE,
 * but FreeBSD/other libcs do not export it from any header -- declare it here. */
extern char **environ;

/**
* Main wsh context
*/
wsh_t *wsh;

/**
* Application entry point
*/
int main(int argc, char **argv, char **envp)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* stdout is a pipe under adb shell -> force unbuffered
	                                       so the prompt and output appear in real order */

	wsh_init();
	wsh_getopt(argc, argv);
	wsh_loadlibs();
	reload_elfs();
	wsh_run();

	return 42;
}

//int wshmain(int argc, char **argv, char **envp) __attribute__((alias("main"))); 

int wshmain()
{
    return main(1, &"wsh", environ);
}

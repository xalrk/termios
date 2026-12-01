#ifndef NATIVE_PROGRAM_H
#define NATIVE_PROGRAM_H

// Registers native programs bundled as frameworks in the app's Frameworks
// directory (Info.plist key LKNativeCommands) as native offload handlers, and
// creates a placeholder for each command in /usr/local/bin when none exists.
// Call once at startup with the root mounted, before the first guest thread
// starts. Does nothing when no framework declares commands.
void native_programs_init(void);

// Creates /usr/local/bin/NAME as a placeholder for a command the app handles,
// unless a file already exists there. Call at startup with the root mounted.
void native_command_install_stub(const char *name);

#endif

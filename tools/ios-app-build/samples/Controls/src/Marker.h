// Launch notes written to Documents/launch.txt in the app container. CI reads
// the file back from the simulator to check what the app did.
#ifndef CONTROLS_MARKER_H
#define CONTROLS_MARKER_H

#ifdef __cplusplus
extern "C" {
#endif
void marker_start(void);
void marker_add(const char *format, ...) __attribute__((format(printf, 1, 2)));
#ifdef __cplusplus
}
#endif

#endif

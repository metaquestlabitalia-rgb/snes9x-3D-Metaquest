#ifndef _MAIN_H_
#define _MAIN_H_

#define MAX_INPUTS 8

#ifdef __cplusplus
extern "C" {
#endif

extern int vr_osd_input_update(void);

/* Full path of a file in the system folder; valid until the next call. */
extern char *vr_system_file(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* _MAIN_H_ */

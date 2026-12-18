/*
 * error.c -- core log messages go to logcat rather than a file.
 */

#include "osd.h"

#ifdef __ANDROID__
#include <android/log.h>
#endif

void error_init(void) {}
void error_shutdown(void) {}

void error(char *format, ...)
{
#if defined(__ANDROID__) && defined(LOGERROR)
  va_list ap;
  va_start(ap, format);
  __android_log_vprint(ANDROID_LOG_DEBUG, "genplus", format, ap);
  va_end(ap);
#else
  (void) format;
#endif
}

#pragma once
// The environment handed to a spawned child. On macOS only a main executable
// defines `environ`; code that may end up in a library has to ask libSystem.

#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif

namespace shigoku {

inline char** child_environ() {
#if defined(__APPLE__)
  return *_NSGetEnviron();
#else
  return ::environ;
#endif
}

}  // namespace shigoku

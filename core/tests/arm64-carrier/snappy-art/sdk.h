#ifndef GW_SNAPPY_ART_SDK_H
#define GW_SNAPPY_ART_SDK_H
#include "session.h"

struct snappy_exports {
  void *decode, *size, *valid;
};

int snappy_open(struct session *, struct snappy_exports *);
int snappy_leave_scope(void);
int snappy_close(void);
int snappy_quarantine(int);
int snappy_await(_Atomic int *);

#endif

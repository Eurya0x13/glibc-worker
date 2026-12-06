/* Host test for tag/truncation failures; no invalid tagged pointer is
 * dereferenced. */
#include "pointer_audit.c"
#include <signal.h>
#include <sys/wait.h>

struct fake_buffer {
  uintptr_t address;
  jlong capacity;
};

static void *JNICALL address(JNIEnv *env, jobject obj) {
  (void)env;
  return (void *)((struct fake_buffer *)obj)->address;
}

static jlong JNICALL capacity(JNIEnv *env, jobject obj) {
  (void)env;
  return ((struct fake_buffer *)obj)->capacity;
}

static const struct JNINativeInterface_ table = {
    .GetDirectBufferAddress = address, .GetDirectBufferCapacity = capacity};

static void scenario(int kind) {
  JNIEnv iface = &table;
  JNIEnv *env = &iface;
  jlong handle = gw_audit_alloc(env, NULL, 96);
  struct record *r = &records[handle - 1];
  struct fake_buffer parent = {r->data, 96};
  struct fake_buffer view = {r->data + 8, 80};
  if (kind == 1) {
    view.address ^= UINT64_C(0x0100000000000000);
  }
  if (kind == 2) {
    view.address &= UINT64_C(0x00000000ffffffff);
  }
  if (kind == 3) {
    view.address++;
  }
  gw_audit_check(env, NULL, handle, (jobject)&view, 17, 32, JNI_TRUE);
  if (kind == 4) {
    gw_audit_free(env, NULL, handle, (jobject)&parent);
  }
  if (kind == 7) {
    view.address ^= UINT64_C(0x0100000000000000);
  }
  gw_audit_check(env, NULL, handle, (jobject)&view, 17, 32, JNI_FALSE);
  if (kind == 5) {
    ((unsigned char *)r->data)[r->capacity] = 0;
  }
  if (kind == 8) {
    parent.address ^= UINT64_C(0x0100000000000000);
  }
  gw_audit_free(env, NULL, handle, (jobject)&parent);
  if (kind == 6) {
    gw_audit_free(env, NULL, handle, (jobject)&parent);
  }
}

int main(void) {
  for (int kind = 0; kind <= 8; ++kind) {
    pid_t child = fork();
    if (child < 0) {
      return 1;
    }
    if (child == 0) {
      scenario(kind);
      _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child) {
      return 1;
    }
    if ((kind == 0 && (!WIFEXITED(status) || WEXITSTATUS(status))) ||
        (kind != 0 && (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT))) {
      fprintf(stderr, "unexpected status for scenario %d: %d\n", kind, status);
      return 1;
    }
  }
  puts(
      "pointer audit: normal and injected pointer, guard and lifetime failures "
      "passed");
  return 0;
}

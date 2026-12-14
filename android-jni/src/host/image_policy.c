#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "image_policy.h"
#include "internal/jni_bytes.h"
#include "loader_backend_internal.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

/* The class ref is promoted to a global before anything else can fail, and
   configure runs exactly once here; the resolve and verify method IDs are retained
   afterwards. All failures funnel through finish so a failed start leaves
   nothing pinned. */
int gw_image_policy_start(struct gw_image_policy *policy, JNIEnv *env,
                          const char *directory, const char *catalog,
                          int allow_direct, struct gw_loader_error *error) {
  memset(policy, 0, sizeof *policy);

  jclass helper = (*env)->FindClass(env, "dev/glibc/worker/GuestImages");
  if (!helper) {
    return gw_loader_fail(error, GW_E_IMAGE,
                          "GuestImages helper not available");
  }

  policy->helper = (jclass)(*env)->NewGlobalRef(env, helper);
  (*env)->DeleteLocalRef(env, helper);
  if (!policy->helper) {
    return gw_loader_fail(error, GW_E_IMAGE,
                          "Cannot retain image policy helper");
  }

  jmethodID configure = (*env)->GetStaticMethodID(
      env, policy->helper, "configureNative", "([B[BZ)V");
  if (!configure) {
    goto fail;
  }
  policy->resolve =
      (*env)->GetStaticMethodID(env, policy->helper, "resolveNative", "([B[B)[B");
  if (!policy->resolve) {
    goto fail;
  }

  policy->verify = (*env)->GetStaticMethodID(
      env, policy->helper, "verifyNative", "([B[B)Z");
  if (!policy->verify) {
    goto fail;
  }

  jbyteArray dir = gw_jni_new_bytes(env, directory);
  if (!dir) {
    goto fail;
  }
  jbyteArray file = gw_jni_new_bytes(env, catalog);
  if (!file) {
    (*env)->DeleteLocalRef(env, dir);
    goto fail;
  }

  (*env)->CallStaticVoidMethod(env, policy->helper, configure, dir, file,
                               (jboolean)allow_direct);
  (*env)->DeleteLocalRef(env, file);
  (*env)->DeleteLocalRef(env, dir);
  if ((*env)->ExceptionCheck(env)) {
    goto fail;
  }

  printf("LOADER_IMAGE_POLICY configured=1 mode=%s\n",
         allow_direct ? "DIRECT_CONTROL" : "INSTALLED_CATALOG");
  return GW_OK;

fail:
  gw_image_policy_finish(policy, env);
  return gw_loader_fail(error, GW_E_IMAGE, "Image policy configuration failed");
}

/* Walk the original absolute path one component at a time. A single
   O_NOFOLLOW on the leaf would still allow a swapped parent symlink. */
static int open_private_image(char *path) {
  if (*path != '/') return -1;
  int dir = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
  char *part = path + 1;
  while (dir >= 0) {
    char *next = strchr(part, '/');
    if (next) *next = 0;
    if (!*part || !strcmp(part, ".") || !strcmp(part, "..")) {
      close(dir);
      return -1;
    }
    int fd = openat(dir, part, O_NOFOLLOW | O_CLOEXEC |
                                    (next ? O_PATH | O_DIRECTORY : O_RDONLY | O_NONBLOCK));
    close(dir);
    if (!next || fd < 0) {
      struct stat st;
      if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
        close(fd);
        return -1;
      }
      return fd;
    }
    dir = fd;
    part = next + 1;
  }
  return -1;
}

static int bind_private_image(JNIEnv *env, struct gw_image_policy *policy,
                              const char *path, char *image, jbyteArray digest,
                              struct gw_loader_error *error) {
  int fd = open_private_image(image);
  if (fd < 0) {
    return gw_loader_fail(error, GW_E_IMAGE, "Cannot open private Guest image");
  }
  snprintf(image, GW_LOADER_PATH, "/proc/self/fd/%d", fd);
  jbyteArray name = gw_jni_new_bytes(env, image);
  if (name) {
    jboolean valid = (*env)->CallStaticBooleanMethod(
        env, policy->helper, policy->verify, name, digest);
    (*env)->DeleteLocalRef(env, name);
    if (!(*env)->ExceptionCheck(env) && valid && gw_loader_pin_image(fd)) {
      printf("GUEST_IMAGE_MAP private=%s descriptor=%s\n", path, image);
      return GW_OK;
    }
  }
  close(fd);
  return gw_loader_fail(error, GW_E_IMAGE, "Private Guest image verification failed");
}

/* Called for every guest image request on a thread with a live JNIEnv. A
   null or throwing resolve is a rejection (GW_E_IMAGE); a Java-side
   rejection exception stays pending in the caller's frame. The returned
   path must fit the fixed GW_LOADER_PATH buffer or the request fails. */
int gw_image_policy_resolve(JNIEnv *env, const char *path,
                            char image[GW_LOADER_PATH],
                            struct gw_loader_error *error, void *context) {
  struct gw_image_policy *policy = context;
  jbyteArray requested = gw_jni_new_bytes(env, path);
  if (!requested) {
    return gw_loader_fail(error, GW_E_IMAGE, "Cannot allocate image path");
  }

  jbyteArray digest = (*env)->NewByteArray(env, 64);
  if (!digest) {
    (*env)->DeleteLocalRef(env, requested);
    return gw_loader_fail(error, GW_E_IMAGE, "Cannot allocate image digest");
  }
  jbyteArray value = (jbyteArray)(*env)->CallStaticObjectMethod(
      env, policy->helper, policy->resolve, requested, digest);
  (*env)->DeleteLocalRef(env, requested);
  int rc = GW_ERROR;
  if ((*env)->ExceptionCheck(env) || !value) {
    gw_loader_fail(error, GW_E_IMAGE, "Image policy rejected the requested library");
  } else if (!gw_jni_read_path(env, value, image, GW_LOADER_PATH)) {
    gw_loader_fail(error, GW_E_IMAGE, "Image policy returned an invalid native path");
  } else {
    jbyte first = 0;
    (*env)->GetByteArrayRegion(env, digest, 0, 1, &first);
    if (!(*env)->ExceptionCheck(env)) {
      rc = first ? bind_private_image(env, policy, path, image, digest, error) : GW_OK;
    }
  }
  if (value) (*env)->DeleteLocalRef(env, value);
  (*env)->DeleteLocalRef(env, digest);
  return rc;
}

/* Must run on a thread attached to the same VM that started the policy;
   safe to call again after a zeroed finish. */
void gw_image_policy_finish(struct gw_image_policy *policy, JNIEnv *env) {
  if (policy->helper) {
    (*env)->DeleteGlobalRef(env, policy->helper);
  }
  memset(policy, 0, sizeof *policy);
}

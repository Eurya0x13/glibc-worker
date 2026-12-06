"""Extend the isolated carrier variant with native GNU children."""

LOGICAL_SELF = """
extern struct pthread *__gw_trial_pd (void) attribute_hidden;
extern struct trial_lifetime *__gw_trial_self_slot (void) attribute_hidden;
"""


def patch_threads(src, replace):
    create = "nptl/pthread_create.c"
    # Use the logical descriptor only for parent/child NPTL operations in
    # this translation unit. A child starts on the real GNU TP as usual.
    replace(
        create,
        '#include "allocatestack.c"',
        '#include "allocatestack.c"\n'
        + LOGICAL_SELF
        + "#undef THREAD_SELF\n#define THREAD_SELF (__gw_trial_pd ())\n",
    )
    text = (src / create).read_text()
    late = text[text.index("static void\nlate_init (void)\n{") :]
    late = late.split("\n}\n", 1)[0] + "\n}"
    replace(
        create,
        late,
        """static void
late_init (void)
{
  /* Cancellation and process-wide credential changes remain disabled. */
}""",
    )
    replace(
        create,
        "  struct pthread *pd = NULL;\n  int err = allocate_stack",
        """  if (iattr->extension != NULL && iattr->extension->sigmask_set)
    {
      if (destroy_default_attr)
        __pthread_attr_destroy (&default_attr.external);
      return ENOTSUP;
    }

  struct pthread *pd = NULL;
  int err = allocate_stack""",
    )
    replace(
        create,
        "  if ((int) RSEQ_GETMEM_ONCE (cpu_id) >= 0)",
        "  if (__gw_trial_self_slot () == NULL && (int) RSEQ_GETMEM_ONCE (cpu_id) >= 0)",
    )
    # Native GNU children use no bionic TLS. This isolated workload admits
    # no process-directed handlers on them. Preserve the caller's mask.
    replace(
        create,
        """  __gw_domain_mask_inherit (&pd->sigmask, &pd->gw_inherited_mask,
      iattr->extension != NULL && iattr->extension->sigmask_set);""",
        """  internal_sigfillset (&pd->sigmask);
  memcpy (&pd->gw_inherited_mask, &pd->sigmask, sizeof pd->gw_inherited_mask);""",
    )
    # The runtime does not support GNU cancellation of a borrowed thread.
    join = "nptl/pthread_join_common.c"
    replace(
        join, '#include "pthreadP.h"', '#include "pthreadP.h"\n' + LOGICAL_SELF
    )
    replace(
        join,
        """  if (cancel)
    __pthread_testcancel ();

  struct pthread *pd = (struct pthread *) threadid;""",
        """  struct pthread *pd = (struct pthread *) threadid;
  if (pd->flags & ATTR_FLAG_GW_DOMAIN)
    return pd == __gw_trial_pd () ? EDEADLK : ENOTSUP;
  if (__gw_trial_self_slot () != NULL)
    cancel = false;
  if (cancel)
    __pthread_testcancel ();""",
    )
    replace(
        join,
        "      struct pthread *self = THREAD_SELF;",
        "      struct pthread *self = __gw_trial_pd ();",
    )
    replace(
        "nptl/pthread_detach.c",
        "  struct pthread *pd = (struct pthread *) th;",
        "  struct pthread *pd = (struct pthread *) th;\n"
        "  if (pd->flags & ATTR_FLAG_GW_DOMAIN)\n    return ENOTSUP;",
    )
    cancel = "nptl/cancellation.c"
    replace(
        cancel,
        '#include "pthreadP.h"',
        '#include "pthreadP.h"\n' + LOGICAL_SELF,
    )
    replace(
        cancel,
        "  struct pthread *pd = THREAD_SELF;",
        "  struct pthread *pd = __gw_trial_pd ();",
    )
    replace(
        cancel,
        "  if (SINGLE_THREAD_P || !cancel_enabled (ch) || cancel_exiting (ch))",
        "  if (__gw_trial_self_slot () != NULL || SINGLE_THREAD_P\n"
        "      || !cancel_enabled (ch) || cancel_exiting (ch))",
    )

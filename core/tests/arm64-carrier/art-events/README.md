# ART events on an ARM64 Guest carrier

The fixture drives ART GC, JVMTI suspension and method sampling while a bionic
carrier executes GNU code. It checks that the event overlaps the Guest PC range,
that GNU TLS and pthread identity survive and that Java can resume JNI calls.
The event observers establish overlap with Native execution. The instrumentation
does not require an ART Unix signal to interrupt that PC.

## Reproduce

Use the ARM64 advanced variant, the two pinned JARs and the environment from
the [carrier fixture](../README.md). The event build produces a separate debug
APK under `app-events`. The runner installs and removes it, launches a fresh
instrumentation process each time, and copies each sampling trace before
uninstalling. The output log must be a new path.

```bash
f=core/tests/arm64-carrier
"$f/build.sh" "$ADVANCED_BUILD" "$LZ4_JAR" "$SNAPPY_JAR" --art-events
python3 "$f/run.py" "$ADVANCED_BUILD/app-events/probe.apk" "$ADVANCED_BUILD/art-events.log" --art-events --rounds 3
```

Run [the trace decoder](check-trace.py) with the trace path and the thread ID
reported by `art_window` to verify the sampled method and trace SHA-256.

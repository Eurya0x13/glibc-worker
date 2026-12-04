package dev.glibcworker.hosttp;

import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;

// Each am instrument invocation gets a fresh app process. The test has no UI.
public final class EventInstrumentation extends Instrumentation {
  private Bundle arguments;

  @Override
  public void onCreate(Bundle args) {
    super.onCreate(args);
    arguments = args;
    start();
  }

  @Override
  public void onStart() {
    String run = arguments.getString("run");
    String event = arguments.getString("event");
    boolean observe = !Boolean.parseBoolean(arguments.getString("observerControl"));
    boolean ok = run != null && event != null && Probe.run(getTargetContext(), run, event, observe);
    Bundle result = new Bundle();
    result.putString("run", run);
    finish(ok ? Activity.RESULT_OK : Activity.RESULT_CANCELED, result);
  }
}

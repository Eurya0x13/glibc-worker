package dev.glibcworker.dualvm;

import android.app.Activity;
import android.app.Instrumentation;
import android.os.Bundle;

public final class ProbeInstrumentation extends Instrumentation {
  private Bundle options;

  @Override
  public void onCreate(Bundle arguments) {
    super.onCreate(arguments);
    options = arguments;
    start();
  }

  @Override
  public void onStart() {
    Probe.launch(getTargetContext(), options, "instrumentation",
        passed -> finish(passed ? Activity.RESULT_OK : Activity.RESULT_CANCELED, new Bundle()));
  }
}

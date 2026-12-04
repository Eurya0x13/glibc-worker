# Run the desktop control under GDB and pass each signal to HotSpot.
set pagination off
set confirm off
handle SIGSEGV nostop noprint pass
handle SIGILL nostop noprint pass
catch signal SIGBUS
commands
  silent
  printf "KERNEL_FAULT signo=%d si_code=%d\n", $_siginfo.si_signo, $_siginfo.si_code
  continue
end
run

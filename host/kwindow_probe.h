#ifndef HENGEVM_KWINDOW_PROBE_H
#define HENGEVM_KWINDOW_PROBE_H

/* Measuring for a direct-mapped kernel window (issue #2; kwindow_probe.c): one line for the log. Run it before the
   machine starts, with no debugger attached. */
const char *hv_kwindow_probe(void);

#endif

/*
 * Nothing, on purpose.
 *
 * The step that builds the storage runtime names this file among its
 * inputs, because the board it was written for keeps its own BootWatchdogPolicy code
 * here. This board does not have that code and does not need it: nothing in
 * the kernel refers to any of its symbols, which was checked rather than
 * assumed, and the storage runtime does not call into it.
 *
 * The file exists so the build has the input it asks for, and is empty so
 * that it cannot quietly become somewhere for unrelated things to live. If
 * this board ever wants BootWatchdogPolicy, it belongs here and this comment should go.
 */

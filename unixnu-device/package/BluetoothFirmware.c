/*
 * Nothing, on purpose.
 *
 * The step that builds the storage runtime names this file among its
 * inputs, because the board it was written for loads Bluetooth firmware
 * from here. This board does not, and nothing in the kernel refers to any
 * of those symbols, which was checked rather than assumed.
 *
 * The file exists so the build has the input it asks for, and is empty so
 * that it cannot quietly become somewhere for unrelated things to live.
 */

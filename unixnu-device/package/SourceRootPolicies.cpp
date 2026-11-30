/*
 * The root policies, as the kernel will need them.
 *
 * Each root window arrives as a signed header and a table of hashes, one per
 * 4096-byte block of its image. The build has already produced those and
 * bundled the headers; what has to happen in the kernel is to authenticate
 * them against the owner anchor linked beside them, and then to answer, for
 * any block of any window, whether what was read off the disk is what was
 * signed.
 *
 * Nothing here yet. The file exists because the build names it, and it is
 * being filled in one requirement at a time: the next thing to learn is
 * which symbols the link actually asks of it, which is cheaper to be told
 * than to guess.
 */

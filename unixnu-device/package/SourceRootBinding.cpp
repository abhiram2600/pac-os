/*
 * Binding the published volumes to the root.
 *
 * Once a disk is published and APFS has found the volumes on it, one of them
 * is the system volume the kernel was told to boot from, and something has
 * to connect the two: match the volume the kernel is waiting for, and hand
 * the authenticated policy for it to the code that checks reads.
 *
 * Nothing here yet, for the same reason as the policies beside it. The build
 * names this file, so it exists; what the link requires of it comes next.
 */

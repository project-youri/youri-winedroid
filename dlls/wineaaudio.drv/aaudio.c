/* The Unix side of this driver is written in Rust: android/wineaaudio.
 * This empty unit keeps Wine's build rules for wineaaudio.so; android/build-wine.sh then
 * puts the Rust library in its place. */

#if 0
#pragma makedep unix
#endif

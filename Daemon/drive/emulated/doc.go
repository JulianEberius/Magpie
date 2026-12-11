// Package emulated is the fake audio CD of Driver/EmulatedDrive.cpp as a
// drive, for testing the daemon on a machine without an optical drive. It
// needs cgo and a C++ compiler, so it is only built with -tags emulated; the
// daemon then accepts -device emulated.
package emulated

//go:build !unix && !windows

package discovery

func enableMulticastLoopback(fd uintptr) {}

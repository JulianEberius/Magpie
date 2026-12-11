//go:build windows

package discovery

import "syscall"

func enableMulticastLoopback(fd uintptr) {
	syscall.SetsockoptInt(syscall.Handle(fd), syscall.IPPROTO_IP, syscall.IP_MULTICAST_LOOP, 1)
}

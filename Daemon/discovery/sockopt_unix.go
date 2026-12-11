//go:build unix

package discovery

import "syscall"

func enableMulticastLoopback(fd uintptr) {
	syscall.SetsockoptInt(int(fd), syscall.IPPROTO_IP, syscall.IP_MULTICAST_LOOP, 1)
}

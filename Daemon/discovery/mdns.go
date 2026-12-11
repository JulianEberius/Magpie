package discovery

import (
	"encoding/binary"
	"fmt"
	"net"
	"sort"
	"strings"
	"sync"
	"time"
)

var group = &net.UDPAddr{IP: net.IPv4(224, 0, 0, 251), Port: 5353}

const (
	servicesName = "_services._dns-sd._udp.local"
	ttlShared    = 4500 // seconds, for the PTR records
	ttlHost      = 120  // seconds, for SRV, TXT and A
)

// link is one network interface the service is announced on.
type link struct {
	conn *net.UDPConn
	ip   net.IP
}

// multicastLinks opens a socket on the mDNS group for every usable interface.
func multicastLinks() []link {
	var links []link
	interfaces, _ := net.Interfaces()
	for _, ifi := range interfaces {
		// Point-to-point interfaces are VPN tunnels and the like, not the local network.
		if ifi.Flags&net.FlagUp == 0 || ifi.Flags&net.FlagMulticast == 0 || ifi.Flags&net.FlagPointToPoint != 0 {
			continue
		}
		var ip net.IP
		addrs, _ := ifi.Addrs()
		for _, addr := range addrs {
			if ipnet, ok := addr.(*net.IPNet); ok && ipnet.IP.To4() != nil {
				ip = ipnet.IP.To4()
				break
			}
		}
		if ip == nil {
			continue
		}
		ifi := ifi
		conn, err := net.ListenMulticastUDP("udp4", &ifi, group)
		if err != nil {
			continue
		}
		// Go turns multicast loopback off. Turn it on so that clients on this
		// machine (and its own mDNS service) see the announcements too.
		if raw, err := conn.SyscallConn(); err == nil {
			raw.Control(func(fd uintptr) { enableMulticastLoopback(fd) })
		}
		links = append(links, link{conn, ip})
	}
	return links
}

// Announcer answers mDNS queries for one service until Close.
type Announcer struct {
	instance, service, host string // full names, without trailing dot
	port                    uint16
	txt                     []byte
	links                   []link
	wg                      sync.WaitGroup
}

func hostLabel(name string) string {
	var b strings.Builder
	for _, c := range strings.ToLower(name) {
		if (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') {
			b.WriteRune(c)
		} else if b.Len() > 0 && !strings.HasSuffix(b.String(), "-") {
			b.WriteByte('-')
		}
	}
	label := strings.Trim(b.String(), "-")
	if label == "" {
		label = "host"
	}
	if len(label) > 40 {
		label = label[:40]
	}
	return label
}

// Announce publishes the service "name" of the given type ("_magpie._tcp") on
// every interface. The host record is "magpie-<name>.local", a name of the
// daemon's own, so it cannot collide with the machine's mDNS host name.
func Announce(name, serviceType string, port int, txt map[string]string) (*Announcer, error) {
	a := &Announcer{
		instance: strings.ReplaceAll(name, ".", "-") + "." + serviceType + ".local",
		service:  serviceType + ".local",
		host:     "magpie-" + hostLabel(name) + ".local",
		port:     uint16(port),
	}
	keys := make([]string, 0, len(txt))
	for key := range txt {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	for _, key := range keys {
		entry := key + "=" + txt[key]
		if len(entry) > 255 {
			entry = entry[:255]
		}
		a.txt = append(append(a.txt, byte(len(entry))), entry...)
	}
	if len(a.txt) == 0 {
		a.txt = []byte{0}
	}
	a.links = multicastLinks()
	if len(a.links) == 0 {
		return nil, fmt.Errorf("no network interface for multicast DNS")
	}
	for _, l := range a.links {
		a.wg.Add(1)
		go a.serve(l)
	}
	go func() { // unsolicited announcements
		for i := 0; i < 3; i++ {
			a.send(false)
			time.Sleep(time.Second)
		}
	}()
	return a, nil
}

func (a *Announcer) records(ip net.IP, goodbye bool) (ptr, enumeration, srv, txt, addr record) {
	shared, host := uint32(ttlShared), uint32(ttlHost)
	if goodbye {
		shared, host = 0, 0
	}
	srvData := binary.BigEndian.AppendUint16([]byte{0, 0, 0, 0}, a.port)
	ptr = record{name: a.service, rtype: typePTR, class: classIN, ttl: shared, data: appendName(nil, a.instance)}
	enumeration = record{name: servicesName, rtype: typePTR, class: classIN, ttl: shared, data: appendName(nil, a.service)}
	srv = record{name: a.instance, rtype: typeSRV, class: classIN | cacheFlush, ttl: host, data: appendName(srvData, a.host)}
	txt = record{name: a.instance, rtype: typeTXT, class: classIN | cacheFlush, ttl: shared, data: a.txt}
	addr = record{name: a.host, rtype: typeA, class: classIN | cacheFlush, ttl: host, data: ip}
	return
}

func (a *Announcer) send(goodbye bool) {
	for _, l := range a.links {
		ptr, _, srv, txt, addr := a.records(l.ip, goodbye)
		l.conn.WriteToUDP(buildResponse([]record{ptr, srv, txt, addr}), group)
	}
}

func (a *Announcer) serve(l link) {
	defer a.wg.Done()
	buf := make([]byte, 9000)
	for {
		n, _, err := l.conn.ReadFromUDP(buf)
		if err != nil {
			return
		}
		m, err := parse(buf[:n])
		if err != nil || m.response {
			continue
		}
		ptr, enumeration, srv, txt, addr := a.records(l.ip, false)
		var answers []record
		for _, q := range m.questions {
			is := func(t uint16) bool { return q.qtype == t || q.qtype == typeANY }
			switch q.name {
			case strings.ToLower(a.service):
				if is(typePTR) {
					answers = append(answers, ptr, srv, txt, addr)
				}
			case servicesName:
				if is(typePTR) {
					answers = append(answers, enumeration)
				}
			case strings.ToLower(a.instance):
				if is(typeSRV) {
					answers = append(answers, srv, addr)
				}
				if is(typeTXT) {
					answers = append(answers, txt)
				}
			case strings.ToLower(a.host):
				if is(typeA) {
					answers = append(answers, addr)
				}
			}
		}
		if len(answers) > 0 {
			l.conn.WriteToUDP(buildResponse(answers), group)
		}
	}
}

// Close withdraws the service.
func (a *Announcer) Close() {
	a.send(true)
	for _, l := range a.links {
		l.conn.Close()
	}
	a.wg.Wait()
}

// Service is a daemon found on the network.
type Service struct {
	Name  string   // instance name, such as the machine's name
	Addrs []string // "ip:port", one per interface the daemon answered on
}

// Browse asks the local network for services of a type and collects answers
// for the given time.
func Browse(serviceType string, wait time.Duration) ([]Service, error) {
	links := multicastLinks()
	if len(links) == 0 {
		return nil, fmt.Errorf("no network interface for multicast DNS")
	}
	service := strings.ToLower(serviceType + ".local")
	var mu sync.Mutex
	instances := map[string]bool{} // instance full name
	srvs := map[string]record{}    // instance (lower case) → SRV
	addrs := map[string][]string{} // host (lower case) → addresses
	var wg sync.WaitGroup
	for _, l := range links {
		wg.Add(1)
		go func(l link) {
			defer wg.Done()
			buf := make([]byte, 9000)
			for {
				n, _, err := l.conn.ReadFromUDP(buf)
				if err != nil {
					return
				}
				m, err := parse(buf[:n])
				if err != nil || !m.response {
					continue
				}
				mu.Lock()
				for _, r := range m.records {
					if r.ttl == 0 {
						continue
					}
					switch {
					case r.rtype == typePTR && strings.ToLower(r.name) == service:
						instances[r.target] = true
					case r.rtype == typeSRV:
						srvs[strings.ToLower(r.name)] = r
					case r.rtype == typeA && len(r.data) == 4:
						host, ip := strings.ToLower(r.name), net.IP(r.data).String()
						if !contains(addrs[host], ip) {
							addrs[host] = append(addrs[host], ip)
						}
					}
				}
				mu.Unlock()
			}
		}(l)
	}
	query := buildQuery(service, typePTR)
	deadline := time.Now().Add(wait)
	for time.Now().Before(deadline) {
		for _, l := range links {
			l.conn.WriteToUDP(query, group)
		}
		time.Sleep(min(wait/3+time.Millisecond, time.Until(deadline)+time.Millisecond))
	}
	for _, l := range links {
		l.conn.Close()
	}
	wg.Wait()

	var found []Service
	for instance := range instances {
		srv, ok := srvs[strings.ToLower(instance)]
		if !ok {
			continue
		}
		ips := addrs[strings.ToLower(srv.target)]
		if len(ips) == 0 {
			continue
		}
		sort.Strings(ips)
		name := instance
		if i := strings.Index(strings.ToLower(instance), "."+service); i > 0 {
			name = instance[:i]
		}
		service := Service{Name: name}
		for _, ip := range ips {
			service.Addrs = append(service.Addrs, net.JoinHostPort(ip, fmt.Sprint(srv.port)))
		}
		found = append(found, service)
	}
	sort.Slice(found, func(i, j int) bool { return found[i].Name < found[j].Name })
	return found, nil
}

func contains(list []string, s string) bool {
	for _, x := range list {
		if x == s {
			return true
		}
	}
	return false
}

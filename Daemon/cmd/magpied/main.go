// magpied serves an optical drive to Magpie clients on the local network.
package main

import (
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/signal"
	"syscall"

	"magpie/discovery"
	"magpie/drive"
	"magpie/protocol"
	"magpie/server"
)

// version is set by the release build (-ldflags "-X main.version=…").
var version = "dev"

func main() {
	hostname, _ := os.Hostname()
	device := flag.String("device", drive.DefaultPath, "optical drive to serve: a device node, or on Linux \"auto\" for the first /dev/sr* that opens")
	listen := flag.String("listen", fmt.Sprintf(":%d", protocol.DefaultPort), "TCP address to listen on")
	name := flag.String("name", hostname, "name shown to clients")
	announce := flag.Bool("announce", true, "announce the service with multicast DNS")
	verbose := flag.Bool("verbose", false, "log every command and its result")
	showVersion := flag.Bool("version", false, "print the version and exit")
	flag.Parse()

	if *showVersion {
		fmt.Println("magpied", version)
		return
	}

	if *device == "" {
		log.Fatal("no default drive on this system: pass -device")
	}
	d, err := drive.Open(*device)
	if err != nil {
		log.Fatalf("opening %s: %v", *device, err)
	}
	listener, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatal(err)
	}
	port := listener.Addr().(*net.TCPAddr).Port
	log.Printf("serving %s on %v as %q", d.Description(), listener.Addr(), *name)

	var announcer *discovery.Announcer
	if *announce {
		announcer, err = discovery.Announce(*name, protocol.ServiceType, port, map[string]string{"v": fmt.Sprint(protocol.Version)})
		if err != nil {
			log.Printf("not announced: %v", err)
		}
	}

	stop := make(chan os.Signal, 1)
	signal.Notify(stop, os.Interrupt, syscall.SIGTERM)
	go func() {
		<-stop
		if announcer != nil {
			announcer.Close()
		}
		d.Close()
		os.Exit(0)
	}()
	log.Fatal((&server.Server{Drive: d, Name: *name, Verbose: *verbose}).Serve(listener))
}

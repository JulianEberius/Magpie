package discovery

import (
	"bytes"
	"testing"
)

func TestRoundTrip(t *testing.T) {
	srvData := appendName([]byte{0, 0, 0, 0, 0x23, 0xDC}, "magpie-box.local")
	msg := buildResponse([]record{
		{name: "_magpie._tcp.local", rtype: typePTR, class: classIN, ttl: 4500, data: appendName(nil, "Box._magpie._tcp.local")},
		{name: "Box._magpie._tcp.local", rtype: typeSRV, class: classIN | cacheFlush, ttl: 120, data: srvData},
		{name: "magpie-box.local", rtype: typeA, class: classIN | cacheFlush, ttl: 120, data: []byte{192, 168, 1, 9}},
	})
	m, err := parse(msg)
	if err != nil || !m.response || len(m.records) != 3 {
		t.Fatalf("%+v %v", m, err)
	}
	if m.records[0].target != "Box._magpie._tcp.local" || m.records[1].port != 9180 || m.records[1].target != "magpie-box.local" ||
		!bytes.Equal(m.records[2].data, []byte{192, 168, 1, 9}) {
		t.Fatalf("%+v", m.records)
	}

	q, err := parse(buildQuery("_magpie._tcp.local", typePTR))
	if err != nil || q.response || len(q.questions) != 1 || q.questions[0].name != "_magpie._tcp.local" || q.questions[0].qtype != typePTR {
		t.Fatalf("%+v %v", q, err)
	}
}

func TestCompressionAndGarbage(t *testing.T) {
	// One question "a.local", one answer whose name is a pointer to offset 12.
	msg := []byte{0, 0, 0x84, 0, 0, 1, 0, 1, 0, 0, 0, 0,
		1, 'a', 5, 'l', 'o', 'c', 'a', 'l', 0, 0, 1, 0, 1,
		0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 0, 0, 1}
	m, err := parse(msg)
	if err != nil || m.records[0].name != "a.local" {
		t.Fatalf("%+v %v", m, err)
	}
	loop := []byte{0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 12, 0, 1, 0, 1} // pointer to itself
	if _, err := parse(loop); err == nil {
		t.Fatal("pointer loop accepted")
	}
	for n := 0; n < len(msg); n++ {
		parse(msg[:n]) // must not panic
	}
}

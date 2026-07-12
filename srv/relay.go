package main

import (
	"bufio"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"log"
	"net"
	"strconv"
	"sync"
	"time"
)

const port = ":9292"

type msg struct {
	Type    string `json:"type"`
	Want    int    `json:"want,omitempty"`
	ID      string `json:"id,omitempty"`
	Slot    int    `json:"slot"`
	Room    string `json:"room,omitempty"`
	Name    string `json:"name,omitempty"`
	Pub     string `json:"pub,omitempty"`
	To      string `json:"to,omitempty"`
	From    string `json:"from,omitempty"`
	Blob    string `json:"blob,omitempty"`
	Token   string `json:"token,omitempty"`
	Message string `json:"message,omitempty"`
	Muted   int    `json:"muted,omitempty"`
	Deaf    int    `json:"deaf,omitempty"`
}

type member struct {
	id    string
	slot  int
	name  string
	pub   string
	room  string
	conn  net.Conn
	wmu   sync.Mutex
	token [16]byte
	udp   *net.UDPAddr
	want  int
}

func (m *member) send(v msg) {
	b, _ := json.Marshal(v)
	m.wmu.Lock()
	defer m.wmu.Unlock()

	m.conn.SetWriteDeadline(time.Now().Add(5 * time.Second))
	m.conn.Write(append(b, '\n'))
}

type hub struct {
	mu      sync.Mutex
	members map[string]*member
	rooms   map[string]map[string]*member
	byToken map[[16]byte]*member
	byAddr  map[string]*member
	udp     *net.UDPConn
	nextID  int
}

type delivery struct {
	to *member
	v  msg
}

func deliver(d []delivery) {
	for _, x := range d {
		x.to.send(x.v)
	}
}

func (h *hub) join(m *member, room, name, pub string) {
	h.mu.Lock()
	out := h.leaveLocked(m)

	m.room, m.name, m.pub = room, name, pub
	if h.rooms[room] == nil {
		h.rooms[room] = map[string]*member{}
	}

	const maxRoom = 16
	if len(h.rooms[room]) >= maxRoom {
		m.room = ""
		out = append(out, delivery{m, msg{Type: "full"}})
		h.mu.Unlock()
		deliver(out)
		return
	}

	used := map[int]bool{}
	for _, o := range h.rooms[room] {
		used[o.slot] = true
	}
	for s := 0; s < maxRoom; s++ {
		if !used[s] {
			m.slot = s
			break
		}
	}
	for _, o := range h.rooms[room] {
		out = append(out, delivery{m, msg{Type: "peer", ID: o.id, Slot: o.slot, Name: o.name, Pub: o.pub}})
		out = append(out, delivery{o, msg{Type: "peer-joined", ID: m.id, Slot: m.slot, Name: m.name, Pub: m.pub}})
	}
	h.rooms[room][m.id] = m
	n := len(h.rooms[room])
	h.mu.Unlock()
	deliver(out)
	log.Printf("%s (%s) joined %s slot %d (%d in room)",
		m.id, m.name, room, m.slot, n)
}

func (h *hub) leaveLocked(m *member) []delivery {
	if m.room == "" {
		return nil
	}
	var out []delivery
	if r := h.rooms[m.room]; r != nil {
		delete(r, m.id)
		for _, o := range r {
			out = append(out, delivery{o, msg{Type: "peer-left", ID: m.id, Slot: m.slot}})
		}
		if len(r) == 0 {
			delete(h.rooms, m.room)
		}
	}
	if m.udp != nil {
		delete(h.byAddr, m.udp.String())
		m.udp = nil
	}
	m.room = ""
	return out
}

func (h *hub) relayCtl(from *member, to string, v msg) {
	h.mu.Lock()
	var t *member
	if r := h.rooms[from.room]; r != nil {
		t = r[to]
	}
	h.mu.Unlock()
	if t == nil {
		from.send(msg{Type: "error", Message: "peer not found: " + to})
		return
	}
	v.From = from.id
	v.To = ""
	t.send(v)
}

func (h *hub) udpLoop() {
	buf := make([]byte, 2048)
	for {
		n, addr, err := h.udp.ReadFromUDP(buf)
		if err != nil || n < 8 || buf[0] != 1 {
			continue
		}
		switch buf[1] {
		case 1:
			if n < 8+16 {
				continue
			}
			var tok [16]byte
			copy(tok[:], buf[8:24])
			h.mu.Lock()
			if m := h.byToken[tok]; m != nil {
				if m.udp != nil {
					delete(h.byAddr, m.udp.String())
				}
				m.udp = addr
				h.byAddr[addr.String()] = m
			}
			h.mu.Unlock()
			h.udp.WriteToUDP(buf[:n], addr)
		case 2, 3, 4:
			layer := -1
			if buf[1] == 3 {
				layer = int(buf[3]>>1) & 3
			}
			h.mu.Lock()
			m := h.byAddr[addr.String()]
			var dests []*net.UDPAddr
			if m != nil && m.room != "" {
				for _, o := range h.rooms[m.room] {
					if o != m && o.udp != nil &&
						(layer < 0 || layer == o.want) {
						dests = append(dests, o.udp)
					}
				}
			}
			h.mu.Unlock()
			for _, d := range dests {
				h.udp.WriteToUDP(buf[:n], d)
			}
		}
	}
}

func (h *hub) serve(conn net.Conn) {
	h.mu.Lock()
	h.nextID++
	m := &member{id: "p" + strconv.Itoa(h.nextID), conn: conn, slot: -1, want: 1}
	rand.Read(m.token[:])
	h.members[m.id] = m
	h.byToken[m.token] = m
	h.mu.Unlock()

	m.send(msg{Type: "welcome", ID: m.id,
		Token: base64.StdEncoding.EncodeToString(m.token[:])})

	sc := bufio.NewScanner(conn)
	sc.Buffer(make([]byte, 64*1024), 64*1024)
	conn.SetReadDeadline(time.Now().Add(120 * time.Second))
	for sc.Scan() {
		conn.SetReadDeadline(time.Now().Add(120 * time.Second))
		var v msg
		if json.Unmarshal(sc.Bytes(), &v) != nil {
			continue
		}
		switch v.Type {
		case "join":
			h.join(m, v.Room, v.Name, v.Pub)
			m.send(msg{Type: "joined", Slot: m.slot})
		case "leave":
			h.mu.Lock()
			out := h.leaveLocked(m)
			h.mu.Unlock()
			deliver(out)
		case "key", "kfreq":
			h.relayCtl(m, v.To, v)
		case "state":
			var out []delivery
			h.mu.Lock()
			v.From = m.id
			if r := h.rooms[m.room]; r != nil {
				for _, o := range r {
					if o != m {
						out = append(out, delivery{o, v})
					}
				}
			}
			h.mu.Unlock()
			deliver(out)
		case "layer":
			h.mu.Lock()
			if v.Want >= 0 && v.Want <= 3 {
				m.want = v.Want
			}
			h.mu.Unlock()
		}
	}

	h.mu.Lock()
	out := h.leaveLocked(m)
	delete(h.members, m.id)
	delete(h.byToken, m.token)
	h.mu.Unlock()
	deliver(out)
	conn.Close()
	log.Printf("%s disconnected", m.id)
}

func main() {
	h := &hub{
		members: map[string]*member{},
		rooms:   map[string]map[string]*member{},
		byToken: map[[16]byte]*member{},
		byAddr:  map[string]*member{},
	}

	ua, err := net.ResolveUDPAddr("udp", port)
	if err != nil {
		log.Fatal(err)
	}
	h.udp, err = net.ListenUDP("udp", ua)
	if err != nil {
		log.Fatal(err)
	}

	h.udp.SetReadBuffer(1 << 20)
	h.udp.SetWriteBuffer(1 << 20)
	go h.udpLoop()

	l, err := net.Listen("tcp", port)
	if err != nil {
		log.Fatal(err)
	}
	log.Println("milna relay on", port, "(tcp control + udp media)")
	for {
		c, err := l.Accept()
		if err != nil {
			continue
		}
		go h.serve(c)
	}
}

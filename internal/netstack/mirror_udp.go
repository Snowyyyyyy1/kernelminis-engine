package netstack

import (
	"bufio"
	"encoding/binary"
	"errors"
	"net"
	"net/netip"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"github.com/sagernet/sing/common/buf"

	"golang.org/x/sys/unix"
)

const (
	udpPayloadSize     = 65535
	udpFrameHeaderSize = 2
	udpBridgeSessions  = 1024
	udpBridgeBacklog   = 64
)

type udpOutbound struct {
	socket *spliceSocket
	port   uint16
}

type udpMirror struct {
	socket   *spliceSocket
	source   netip.AddrPort
	attached bool
}

func (u *udpMirror) rebind(binding mirrorBinding) bool {
	return !binding.bridge && binding.target == u.source
}

func (u *udpMirror) Close() error {
	return u.socket.Close()
}

type udpBridge struct {
	mirror   *portMirror
	conn     *net.UDPConn
	binding  atomic.Pointer[mirrorBinding]
	access   sync.Mutex
	closed   bool
	sessions map[netip.AddrPort]*udpBridgeSession
}

type udpBridgeSession struct {
	owner     *udpBridge
	peer      netip.AddrPort
	active    atomic.Int64
	stream    net.Conn
	queue     chan *buf.Buffer
	done      chan struct{}
	closeOnce sync.Once
}

func (m *portMirror) listenUDP(key mirrorKey, binding mirrorBinding) (mirrorHost, error) {
	network := "udp4"
	if key.inet6 {
		network = "udp6"
	}
	conn, err := net.ListenUDP(network, net.UDPAddrFromAddrPort(netip.AddrPortFrom(binding.bind, key.port)))
	if err != nil {
		return nil, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		conn.Close()
		return nil, err
	}
	if !binding.bridge {
		outbound, loaded := m.outbound[binding.target]
		if loaded {
			outbound.socket.Close()
		} else {
			m.stack.stack.OpenUDPSession(binding.target)
		}
		return &udpMirror{socket: &spliceSocket{conn: conn}, source: binding.target}, nil
	}
	entry := &udpBridge{mirror: m, conn: conn, sessions: make(map[netip.AddrPort]*udpBridgeSession)}
	entry.binding.Store(&binding)
	generation := m.generation
	m.workers.Go(func() {
		entry.loopRead(generation)
	})
	return entry, nil
}

func (u *udpBridge) rebind(binding mirrorBinding) bool {
	current := u.binding.Load()
	if !binding.bridge || current.bind != binding.bind {
		return false
	}
	if *current != binding {
		u.binding.Store(&binding)
		u.mirror.workers.Go(func() {
			u.reset(false)
		})
	}
	return true
}

func (u *udpBridge) Close() error {
	return u.conn.Close()
}

func (u *udpBridge) reset(closed bool) {
	u.access.Lock()
	sessions := u.sessions
	u.sessions = make(map[netip.AddrPort]*udpBridgeSession)
	u.closed = closed
	u.access.Unlock()
	for _, session := range sessions {
		session.close()
	}
}

func (u *udpBridge) loopRead(generation uint64) {
	defer u.reset(true)
	buffer := make([]byte, udpPayloadSize)
	for {
		n, peer, err := u.conn.ReadFromUDPAddrPort(buffer)
		if err != nil {
			if !errors.Is(err, net.ErrClosed) {
				time.Sleep(50 * time.Millisecond)
				u.mirror.recover(generation)
			}
			return
		}
		session := u.session(peer)
		if session != nil {
			session.deliver(buffer[:n])
		}
	}
}

func (u *udpBridge) session(peer netip.AddrPort) *udpBridgeSession {
	u.access.Lock()
	defer u.access.Unlock()
	session := u.sessions[peer]
	if session != nil || u.closed {
		return session
	}
	if len(u.sessions) >= udpBridgeSessions {
		var idle *udpBridgeSession
		for _, candidate := range u.sessions {
			if idle == nil || candidate.active.Load() < idle.active.Load() {
				idle = candidate
			}
		}
		delete(u.sessions, idle.peer)
		idle.close()
	}
	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		return nil
	}
	unix.CloseOnExec(pair[0])
	unix.CloseOnExec(pair[1])
	file := os.NewFile(uintptr(pair[0]), "swipterm-udp-mirror")
	stream, err := net.FileConn(file)
	file.Close()
	if err != nil {
		unix.Close(pair[1])
		return nil
	}
	session = &udpBridgeSession{
		owner:  u,
		peer:   peer,
		stream: stream,
		queue:  make(chan *buf.Buffer, udpBridgeBacklog),
		done:   make(chan struct{}),
	}
	session.active.Store(time.Now().UnixNano())
	target := u.binding.Load().target
	u.mirror.workers.Go(func() {
		session.loopBridge(target, pair[1])
	})
	u.sessions[peer] = session
	return session
}

func (u *udpBridge) release(session *udpBridgeSession) {
	u.access.Lock()
	if u.sessions[session.peer] == session {
		delete(u.sessions, session.peer)
	}
	u.access.Unlock()
	session.close()
}

func (s *udpBridgeSession) close() {
	s.closeOnce.Do(func() {
		close(s.done)
		s.stream.Close()
	})
}

func (s *udpBridgeSession) deliver(payload []byte) {
	s.active.Store(time.Now().UnixNano())
	frame := buf.NewSize(udpFrameHeaderSize + len(payload))
	binary.BigEndian.PutUint16(frame.Extend(udpFrameHeaderSize), uint16(len(payload)))
	frame.Write(payload)
	select {
	case s.queue <- frame:
	default:
		frame.Release()
	}
}

func (s *udpBridgeSession) extend() bool {
	expiry := time.Unix(0, s.active.Load()).Add(udpTimeout)
	if !time.Now().Before(expiry) {
		return false
	}
	return s.stream.SetReadDeadline(expiry) == nil
}

func (s *udpBridgeSession) loopBridge(target netip.AddrPort, guest int) {
	defer s.owner.release(s)
	err := s.owner.mirror.stack.network.Bridge(true, target.Addr().Is6(), guest, target.Port())
	if err != nil {
		unix.Close(guest)
		return
	}
	s.owner.mirror.workers.Go(func() {
		for {
			select {
			case frame := <-s.queue:
				_, err := s.stream.Write(frame.Bytes())
				frame.Release()
				if err != nil {
					s.close()
					return
				}
			case <-s.done:
				return
			}
		}
	})
	s.extend()
	reader := bufio.NewReaderSize(s.stream, udpFrameHeaderSize+udpPayloadSize)
	for {
		frame, err := reader.Peek(udpFrameHeaderSize)
		if err == nil {
			frame, err = reader.Peek(udpFrameHeaderSize + int(binary.BigEndian.Uint16(frame)))
		}
		if err != nil {
			if errors.Is(err, os.ErrDeadlineExceeded) && s.extend() {
				continue
			}
			return
		}
		s.active.Store(time.Now().UnixNano())
		s.owner.conn.WriteToUDPAddrPort(frame[udpFrameHeaderSize:], s.peer)
		reader.Discard(len(frame))
	}
}

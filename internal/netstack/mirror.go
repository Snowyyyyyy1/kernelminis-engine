package netstack

import (
	"context"
	"errors"
	"io"
	"maps"
	"net"
	"net/netip"
	"slices"
	"sync"
	"sync/atomic"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/vmm"

	"golang.org/x/sys/unix"
)

type mirrorKey struct {
	udp   bool
	inet6 bool
	port  uint16
}

type guestListener struct {
	udp     bool
	address netip.AddrPort
}

type guestOwner struct {
	pid     uint32
	name    string
	session bool
}

type mirrorBinding struct {
	bind   netip.Addr
	target netip.AddrPort
	bridge bool
}

type mirrorHost interface {
	io.Closer
	rebind(binding mirrorBinding) bool
}

type tcpMirror struct {
	listener *net.TCPListener
	binding  atomic.Pointer[mirrorBinding]
}

func (t *tcpMirror) rebind(binding mirrorBinding) bool {
	if t.binding.Load().bind != binding.bind {
		return false
	}
	t.binding.Store(&binding)
	return true
}

func (t *tcpMirror) Close() error {
	return t.listener.Close()
}

type portMirror struct {
	stack      *Stack
	access     sync.Mutex
	closed     bool
	generation uint64
	canary     *net.UDPConn
	guest      map[guestListener]guestOwner
	hosts      map[mirrorKey]mirrorHost
	bindings   map[mirrorKey]mirrorBinding
	failures   map[mirrorKey]error
	forwarding map[mirrorKey]bool
	outbound   map[netip.AddrPort]udpOutbound
	changed    chan struct{}
	workers    sync.WaitGroup
}

func newPortMirror(stack *Stack) *portMirror {
	m := &portMirror{
		stack:      stack,
		guest:      make(map[guestListener]guestOwner),
		hosts:      make(map[mirrorKey]mirrorHost),
		bindings:   make(map[mirrorKey]mirrorBinding),
		failures:   make(map[mirrorKey]error),
		forwarding: make(map[mirrorKey]bool),
		outbound:   make(map[netip.AddrPort]udpOutbound),
		changed:    make(chan struct{}, 1),
	}
	m.watchLocked()
	return m
}

func (m *portMirror) update(listeners []vmm.Listener, reset bool) {
	m.access.Lock()
	defer m.access.Unlock()
	if m.closed {
		return
	}
	ports := make(map[mirrorKey]struct{})
	if reset {
		for listener := range m.guest {
			ports[mirrorKey{udp: listener.udp, port: listener.address.Port()}] = struct{}{}
		}
		clear(m.guest)
	}
	for _, listener := range listeners {
		key := guestListener{udp: listener.UDP, address: listener.Address}
		if listener.Added {
			m.guest[key] = guestOwner{pid: listener.PID, name: listener.Name, session: listener.Session}
		} else {
			delete(m.guest, key)
		}
		ports[mirrorKey{udp: listener.UDP, port: listener.Address.Port()}] = struct{}{}
	}
	for port := range ports {
		m.reconcileLocked(port.udp, port.port)
	}
	m.notifyLocked()
}

func (m *portMirror) setForwarding(udp bool, port uint16, enabled bool) {
	m.access.Lock()
	defer m.access.Unlock()
	m.forwarding[mirrorKey{udp: udp, port: port}] = enabled
	if m.closed {
		return
	}
	m.reconcileLocked(udp, port)
	m.notifyLocked()
}

func (m *portMirror) forwardedLocked(udp bool, port uint16) bool {
	if enabled, loaded := m.forwarding[mirrorKey{udp: udp, port: port}]; loaded {
		return enabled
	}
	for listener, owner := range m.guest {
		if owner.session && listener.udp == udp && listener.address.Port() == port {
			return true
		}
	}
	return false
}

func (m *portMirror) notifyLocked() {
	select {
	case m.changed <- struct{}{}:
	default:
	}
}

func (m *portMirror) reconcileLocked(udp bool, port uint16) {
	var inet4Any, inet4Loopback, inet6Any, inet6Loopback bool
	for listener := range m.guest {
		if listener.udp != udp || listener.address.Port() != port {
			continue
		}
		switch listener.address.Addr() {
		case netip.IPv4Unspecified():
			inet4Any = true
		case netip.AddrFrom4([4]byte{127, 0, 0, 1}):
			inet4Loopback = true
		case netip.IPv6Unspecified():
			inet6Any = true
		case netip.IPv6Loopback():
			inet6Loopback = true
		}
	}
	var inet4, inet6 mirrorBinding
	switch {
	case inet4Any:
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: netip.AddrPortFrom(inet4Guest, port)}
	case inet6Any && udp:
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: netip.AddrPortFrom(inet4Guest, port)}
	case inet6Any:
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: netip.AddrPortFrom(inet6Guest, port)}
	case inet4Loopback:
		inet4 = mirrorBinding{bind: netip.AddrFrom4([4]byte{127, 0, 0, 1}), target: netip.AddrPortFrom(netip.AddrFrom4([4]byte{127, 0, 0, 1}), port), bridge: true}
	}
	switch {
	case inet6Any:
		inet6 = mirrorBinding{bind: netip.IPv6Unspecified(), target: netip.AddrPortFrom(inet6Guest, port)}
	case inet6Loopback:
		inet6 = mirrorBinding{bind: netip.IPv6Loopback(), target: netip.AddrPortFrom(netip.IPv6Loopback(), port), bridge: true}
	}
	if !m.forwardedLocked(udp, port) {
		inet4, inet6 = mirrorBinding{}, mirrorBinding{}
	}
	m.applyLocked(mirrorKey{udp: udp, inet6: false, port: port}, inet4)
	m.applyLocked(mirrorKey{udp: udp, inet6: true, port: port}, inet6)
}

func (m *portMirror) applyLocked(key mirrorKey, binding mirrorBinding) {
	defer m.notifyLocked()
	if !binding.bind.IsValid() {
		delete(m.bindings, key)
		delete(m.failures, key)
	} else {
		m.bindings[key] = binding
	}
	current := m.hosts[key]
	if current != nil && binding.bind.IsValid() && current.rebind(binding) {
		return
	}
	if current != nil {
		current.Close()
		delete(m.hosts, key)
	}
	if !binding.bind.IsValid() {
		return
	}
	var (
		host mirrorHost
		err  error
	)
	if key.udp {
		host, err = m.listenUDP(key, binding)
		if errors.Is(err, unix.EADDRINUSE) {
			for _, outbound := range m.outbound {
				if outbound.port == key.port {
					outbound.socket.Close()
				}
			}
		}
	} else {
		host, err = m.listenTCP(key, binding)
	}
	if err == nil {
		m.hosts[key] = host
		delete(m.failures, key)
	} else {
		m.failures[key] = err
	}
}

func (m *portMirror) listenTCP(key mirrorKey, binding mirrorBinding) (*tcpMirror, error) {
	network := "tcp4"
	if key.inet6 {
		network = "tcp6"
	}
	listener, err := net.ListenTCP(network, net.TCPAddrFromAddrPort(netip.AddrPortFrom(binding.bind, key.port)))
	if err != nil {
		return nil, err
	}
	entry := &tcpMirror{listener: listener}
	entry.binding.Store(&binding)
	m.workers.Go(func() {
		m.loopAccept(entry)
	})
	return entry, nil
}

func (m *portMirror) loopAccept(entry *tcpMirror) {
	for {
		conn, err := entry.listener.AcceptTCP()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return
			}
			time.Sleep(50 * time.Millisecond)
			continue
		}
		binding := entry.binding.Load()
		m.workers.Go(func() {
			m.forward(conn, binding)
		})
	}
}

func (m *portMirror) forward(conn *net.TCPConn, binding *mirrorBinding) {
	if binding.bridge {
		m.bridge(conn, binding.target)
		return
	}
	source := inet4Gateway
	if binding.target.Addr().Is6() {
		source = inet6Gateway
	}
	ctx, cancel := context.WithTimeout(m.stack.ctx, tcpConnectTimeout)
	goConn, err := m.stack.stack.DialTCP(ctx, source, binding.target)
	cancel()
	if err != nil {
		conn.Close()
		return
	}
	spliceConnection(goConn, conn, nil)
}

func (m *portMirror) bridge(conn *net.TCPConn, target netip.AddrPort) {
	raw, err := conn.SyscallConn()
	if err != nil {
		conn.Close()
		return
	}
	fd := -1
	var dupErr error
	err = raw.Control(func(descriptor uintptr) {
		fd, dupErr = unix.FcntlInt(descriptor, unix.F_DUPFD_CLOEXEC, 0)
	})
	conn.Close()
	if E.Errors(err, dupErr) != nil {
		return
	}
	if m.stack.network.Bridge(false, target.Addr().Is6(), fd, target.Port()) != nil {
		unix.Close(fd)
	}
}

func (m *portMirror) watchLocked() {
	canary, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return
	}
	m.canary = canary
	generation := m.generation
	m.workers.Go(func() {
		var buffer [1]byte
		for {
			_, _, err := canary.ReadFromUDPAddrPort(buffer[:])
			if errors.Is(err, net.ErrClosed) {
				return
			}
			if err != nil {
				m.recover(generation)
				return
			}
		}
	})
}

func (m *portMirror) recover(generation uint64) {
	m.access.Lock()
	defer m.access.Unlock()
	if m.closed || m.generation != generation {
		return
	}
	m.generation++
	if m.canary != nil {
		m.canary.Close()
		m.canary = nil
	}
	for key, host := range m.hosts {
		host.Close()
		delete(m.hosts, key)
	}
	for _, key := range slices.Collect(maps.Keys(m.bindings)) {
		m.applyLocked(key, m.bindings[key])
	}
	m.watchLocked()
}

func (m *portMirror) listenOutbound(source netip.AddrPort) (*spliceSocket, bool, error) {
	m.access.Lock()
	defer m.access.Unlock()
	host, isMirror := m.hosts[mirrorKey{udp: true, inet6: source.Addr().Is6(), port: source.Port()}].(*udpMirror)
	if isMirror && host.source == source && !host.attached {
		host.attached = true
		return host.socket, true, nil
	}
	network := "udp4"
	if source.Addr().Is6() {
		network = "udp6"
	}
	conn, err := net.ListenUDP(network, nil)
	if err != nil {
		return nil, false, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		conn.Close()
		return nil, false, err
	}
	socket := &spliceSocket{conn: conn}
	m.outbound[source] = udpOutbound{socket: socket, port: conn.LocalAddr().(*net.UDPAddr).AddrPort().Port()}
	return socket, false, nil
}

func (m *portMirror) releaseOutbound(source netip.AddrPort, socket *spliceSocket) {
	m.access.Lock()
	defer m.access.Unlock()
	keys := []mirrorKey{{udp: true, inet6: source.Addr().Is6(), port: source.Port()}}
	outbound, loaded := m.outbound[source]
	if loaded && outbound.socket == socket {
		delete(m.outbound, source)
		keys = append(keys, mirrorKey{udp: true, port: outbound.port}, mirrorKey{udp: true, inet6: true, port: outbound.port})
	}
	if m.closed {
		return
	}
	host, isMirror := m.hosts[keys[0]].(*udpMirror)
	switch {
	case isMirror && host.socket == socket:
		delete(m.hosts, keys[0])
	case isMirror && host.source == source && !host.attached:
		m.stack.stack.OpenUDPSession(source)
	}
	for _, key := range keys {
		binding, wanted := m.bindings[key]
		if wanted && m.hosts[key] == nil {
			m.applyLocked(key, binding)
		}
	}
}

func (m *portMirror) hasHostListener(udp bool, inet6 bool, port uint16) bool {
	m.access.Lock()
	defer m.access.Unlock()
	return m.hosts[mirrorKey{udp: udp, inet6: inet6, port: port}] != nil
}

func (m *portMirror) close() {
	m.access.Lock()
	m.closed = true
	if m.canary != nil {
		m.canary.Close()
	}
	for _, host := range m.hosts {
		host.Close()
	}
	clear(m.hosts)
	m.access.Unlock()
	m.workers.Wait()
}

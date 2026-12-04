package netstack

import (
	"context"
	"io"
	"net"
	"net/netip"
	"sync"
	"syscall"
	"time"

	"github.com/sagernet/sing-tun"
	M "github.com/sagernet/sing/common/metadata"
	N "github.com/sagernet/sing/common/network"

	"golang.org/x/sys/unix"
)

const (
	tcpConnectTimeout = 75 * time.Second
	udpSendBuffer     = 256 << 10
)

type ConnectionManager struct {
	mirror *portMirror
}

func (m *ConnectionManager) NewConnection(ctx context.Context, conn *tun.GoConn, destination M.Socksaddr, onClose N.CloseHandlerFunc) {
	dialer := net.Dialer{Timeout: tcpConnectTimeout}
	remote, err := dialer.DialContext(ctx, N.NetworkTCP, destination.String())
	if err != nil {
		N.CloseOnHandshakeFailure(conn, onClose, err)
		return
	}
	err = N.ReportConnHandshakeSuccess(conn, remote)
	if err != nil {
		remote.Close()
		N.CloseOnHandshakeFailure(conn, onClose, err)
		return
	}
	spliceConnection(conn, remote.(*net.TCPConn), onClose)
}

func spliceConnection(conn *tun.GoConn, remote *net.TCPConn, onClose N.CloseHandlerFunc) {
	onClose = closeHandler(conn, onClose)
	if !conn.Splice(&spliceSocket{conn: remote}, tun.SpliceOptions{OnClose: onClose}) {
		remote.Close()
		onClose(net.ErrClosed)
	}
}

func (m *ConnectionManager) NewPacketConnection(conn *tun.UDPNatConn, source netip.AddrPort, onClose N.CloseHandlerFunc) {
	remote, mirrored, err := m.mirror.listenOutbound(source)
	if err != nil {
		N.CloseOnHandshakeFailure(conn, onClose, err)
		return
	}
	if index := multicastInterfaceIndex(); index != 0 {
		if raw, rawErr := remote.SyscallConn(); rawErr == nil {
			_ = raw.Control(func(descriptor uintptr) {
				if source.Addr().Is6() {
					_ = unix.SetsockoptInt(int(descriptor), unix.IPPROTO_IPV6, unix.IPV6_MULTICAST_IF, index)
				} else {
					_ = unix.SetsockoptInt(int(descriptor), unix.IPPROTO_IP, unix.IP_MULTICAST_IFINDEX, index)
				}
			})
		}
	}
	closeConn := closeHandler(conn, onClose)
	onClose = func(err error) {
		closeConn(err)
		go m.mirror.releaseOutbound(source, remote)
	}
	timeout := udpTimeout
	if mirrored {
		timeout = 0
		conn.SetTimeout(0)
	}
	gateway, loopback := M.Socksaddr{Addr: inet4Gateway}, M.Socksaddr{Addr: netip.AddrFrom4([4]byte{127, 0, 0, 1})}
	if source.Addr().Is6() {
		gateway, loopback = M.Socksaddr{Addr: inet6Gateway}, M.Socksaddr{Addr: netip.IPv6Loopback()}
	}
	if !conn.Splice(remote, tun.SplicePacketOptions{
		SpliceOptions: tun.SpliceOptions{OnClose: onClose},
		Timeout:       timeout,
		NAT:           tun.PacketNAT{Origin: gateway, Destination: loopback},
	}) {
		remote.Close()
		onClose(net.ErrClosed)
	}
}

func multicastInterfaceIndex() int {
	interfaces, err := net.Interfaces()
	if err != nil {
		return 0
	}
	const required = net.FlagUp | net.FlagBroadcast | net.FlagMulticast
	for _, networkInterface := range interfaces {
		if networkInterface.Flags&required != required || networkInterface.Flags&(net.FlagLoopback|net.FlagPointToPoint) != 0 {
			continue
		}
		addresses, err := networkInterface.Addrs()
		if err != nil {
			continue
		}
		for _, address := range addresses {
			ipNet, ok := address.(*net.IPNet)
			if !ok {
				continue
			}
			if parsed, valid := netip.AddrFromSlice(ipNet.IP); valid && parsed.Unmap().IsGlobalUnicast() {
				return networkInterface.Index
			}
		}
	}
	return 0
}

func closeHandler(conn io.Closer, onClose N.CloseHandlerFunc) N.CloseHandlerFunc {
	return func(err error) {
		if onClose != nil {
			onClose(err)
		}
		conn.Close()
	}
}

type syscallCloser interface {
	syscall.Conn
	io.Closer
}

type spliceSocket struct {
	conn   syscallCloser
	access sync.Mutex
	owner  io.Closer
	closed bool
}

func (s *spliceSocket) SyscallConn() (syscall.RawConn, error) {
	return s.conn.SyscallConn()
}

func (s *spliceSocket) Attach(owner io.Closer) (io.Closer, bool) {
	s.access.Lock()
	defer s.access.Unlock()
	if s.closed || s.owner != nil {
		return nil, false
	}
	s.owner = owner
	return s.conn, true
}

func (s *spliceSocket) Detach() {
	s.access.Lock()
	s.owner = nil
	closed := s.closed
	s.access.Unlock()
	if closed {
		s.conn.Close()
	}
}

func (s *spliceSocket) Close() error {
	s.access.Lock()
	s.closed = true
	owner := s.owner
	s.access.Unlock()
	if owner != nil {
		return owner.Close()
	}
	return s.conn.Close()
}

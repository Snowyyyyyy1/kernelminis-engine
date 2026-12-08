package netstack

import (
	"context"
	"net"
	"net/netip"

	"github.com/sagernet/sing-tun"
	"github.com/sagernet/sing-tun/gtcpip/header"
	M "github.com/sagernet/sing/common/metadata"
	N "github.com/sagernet/sing/common/network"
)

func (s *Stack) JudgeFlow(network uint8, source netip.AddrPort, destination netip.AddrPort, firstPacket []byte) tun.FlowVerdict {
	address := destination.Addr()
	virtual := inet4Prefix.Contains(address) || inet6Prefix.Contains(address)
	switch network {
	case uint8(header.ICMPv4ProtocolNumber), uint8(header.ICMPv6ProtocolNumber):
		if virtual {
			return tun.FlowVerdict{Action: tun.ActionAccept}
		}
		return tun.FlowVerdict{Action: tun.ActionFlow, Port: s.icmp}
	}
	tcp := network == uint8(header.TCPProtocolNumber)
	accept := tun.FlowVerdict{Action: tun.ActionAccept}
	if s.blockDevicePairing && tcp && destination.Port() >= devicePairingMinPort {
		accept.NewInspector = newDevicePairingInspector
	}
	if !virtual {
		return accept
	}
	if address == inet4Gateway || address == inet6Gateway {
		udp := network == uint8(header.UDPProtocolNumber)
		if (tcp || udp) && !s.mirror.hasHostListener(udp, address.Is6(), destination.Port()) && (tcp || hostServesUDP(address.Is6(), destination.Port())) {
			return accept
		}
	}
	return tun.FlowVerdict{Action: tun.ActionReject}
}

func hostServesUDP(inet6 bool, port uint16) bool {
	loopback := netip.AddrFrom4([4]byte{127, 0, 0, 1})
	if inet6 {
		loopback = netip.IPv6Loopback()
	}
	probe, err := net.ListenUDP(N.NetworkUDP, net.UDPAddrFromAddrPort(netip.AddrPortFrom(loopback, port)))
	if err != nil {
		return true
	}
	probe.Close()
	return false
}

func (s *Stack) NewDNSPacket(payload []byte, source M.Socksaddr, destination M.Socksaddr, writer N.PacketWriter) {
}

func (s *Stack) NewConnectionEx(ctx context.Context, conn net.Conn, source M.Socksaddr, destination M.Socksaddr, onClose N.CloseHandlerFunc) {
	switch destination.Addr {
	case inet4Gateway:
		destination.Addr = netip.AddrFrom4([4]byte{127, 0, 0, 1})
	case inet6Gateway:
		destination.Addr = netip.IPv6Loopback()
	}
	s.connection.NewConnection(ctx, conn.(*tun.GoConn), destination, onClose)
}

func (s *Stack) NewPacketConnectionEx(ctx context.Context, conn N.PacketConn, source M.Socksaddr, destination M.Socksaddr, onClose N.CloseHandlerFunc) {
	s.connection.NewPacketConnection(conn.(*tun.UDPNatConn), source.AddrPort(), onClose)
}

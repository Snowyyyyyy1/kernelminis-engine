package libswipterm

import (
	"errors"

	"github.com/swipt-automation/SwiptermKit/internal/netstack"

	"golang.org/x/sys/unix"
)

type Network struct {
	stack *netstack.Stack
}

type NetworkStatusHandler interface {
	StatusChanged()
}

type NetworkStatus struct {
	ports []netstack.MirrorStatus
}

type NetworkPort struct {
	UDP       bool
	Port      int32
	Forwarded bool
	status    netstack.MirrorStatus
}

type NetworkProcess struct {
	Address string
	PID     int32
	Name    string
	Session bool
}

type NetworkBinding struct {
	Address      string
	Bound        bool
	AddressInUse bool
	Error        string
}

func CreateNetwork(blockDevicePairing bool) (*Network, error) {
	stack, err := netstack.New(blockDevicePairing)
	if err != nil {
		return nil, err
	}
	return &Network{stack: stack}, nil
}

func (n *Network) Handle() int64 {
	return int64(n.stack.Handle())
}

func (n *Network) SetStatusHandler(handler NetworkStatusHandler) {
	go func() {
		for {
			select {
			case <-n.stack.Done():
				return
			case <-n.stack.MirrorChanged():
				handler.StatusChanged()
			}
		}
	}()
}

func (n *Network) SetForwarding(udp bool, port int32, enabled bool) {
	n.stack.SetForwarding(udp, uint16(port), enabled)
}

func (n *Network) Status() *NetworkStatus {
	return &NetworkStatus{ports: n.stack.MirrorStatus()}
}

func (n *Network) Close() error {
	return n.stack.Close()
}

func (s *NetworkStatus) PortCount() int32 {
	return int32(len(s.ports))
}

func (s *NetworkStatus) Port(index int32) *NetworkPort {
	status := s.ports[index]
	return &NetworkPort{UDP: status.UDP, Port: int32(status.Port), Forwarded: status.Forwarded, status: status}
}

func (p *NetworkPort) ProcessCount() int32 {
	return int32(len(p.status.Processes))
}

func (p *NetworkPort) Process(index int32) *NetworkProcess {
	process := p.status.Processes[index]
	return &NetworkProcess{Address: process.Address.String(), PID: int32(process.PID), Name: process.Name, Session: process.Session}
}

func (p *NetworkPort) BindingCount() int32 {
	return int32(len(p.status.Bindings))
}

func (p *NetworkPort) Binding(index int32) *NetworkBinding {
	binding := p.status.Bindings[index]
	result := &NetworkBinding{
		Address:      binding.Address.String(),
		Bound:        binding.Bound,
		AddressInUse: errors.Is(binding.Err, unix.EADDRINUSE),
	}
	if binding.Err != nil {
		result.Error = binding.Err.Error()
	}
	return result
}

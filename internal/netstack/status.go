package netstack

import (
	"cmp"
	"net/netip"
	"slices"
)

type MirrorStatus struct {
	UDP       bool
	Port      uint16
	Forwarded bool
	Processes []MirrorProcess
	Bindings  []MirrorBinding
}

type MirrorProcess struct {
	Address netip.Addr
	PID     uint32
	Name    string
	Session bool
}

type MirrorBinding struct {
	Address netip.Addr
	Bound   bool
	Err     error
}

func (s *Stack) Done() <-chan struct{} {
	return s.ctx.Done()
}

func (s *Stack) SetForwarding(udp bool, port uint16, enabled bool) {
	s.mirror.setForwarding(udp, port, enabled)
}

func (s *Stack) MirrorChanged() <-chan struct{} {
	return s.mirror.changed
}

func (s *Stack) MirrorStatus() []MirrorStatus {
	m := s.mirror
	m.access.Lock()
	defer m.access.Unlock()
	type portKey struct {
		udp  bool
		port uint16
	}
	ports := make(map[portKey]*MirrorStatus)
	for listener, owner := range m.guest {
		key := portKey{udp: listener.udp, port: listener.address.Port()}
		status := ports[key]
		if status == nil {
			status = &MirrorStatus{UDP: key.udp, Port: key.port, Forwarded: m.forwardedLocked(key.udp, key.port)}
			ports[key] = status
		}
		status.Processes = append(status.Processes, MirrorProcess{
			Address: listener.address.Addr(),
			PID:     owner.pid,
			Name:    owner.name,
			Session: owner.session,
		})
	}
	for key, binding := range m.bindings {
		status := ports[portKey{udp: key.udp, port: key.port}]
		if status == nil {
			continue
		}
		status.Bindings = append(status.Bindings, MirrorBinding{
			Address: binding.bind,
			Bound:   m.hosts[key] != nil,
			Err:     m.failures[key],
		})
	}
	statuses := make([]MirrorStatus, 0, len(ports))
	for _, status := range ports {
		slices.SortFunc(status.Processes, func(a, b MirrorProcess) int {
			return a.Address.Compare(b.Address)
		})
		slices.SortFunc(status.Bindings, func(a, b MirrorBinding) int {
			return a.Address.Compare(b.Address)
		})
		statuses = append(statuses, *status)
	}
	slices.SortFunc(statuses, func(a, b MirrorStatus) int {
		if a.Port != b.Port {
			return cmp.Compare(a.Port, b.Port)
		}
		if a.UDP == b.UDP {
			return 0
		}
		if a.UDP {
			return 1
		}
		return -1
	})
	return statuses
}

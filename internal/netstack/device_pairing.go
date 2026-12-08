package netstack

import "github.com/sagernet/sing-tun"

// Every RPPairing frame starts with a magic (idevice 49e9584,
// idevice/src/remote_pairing/mod.rs:43; idevice/src/remote_pairing/socket.rs:73-74),
// and lockdownd answers with a big-endian length followed by an XML property
// list (libimobiledevice 0d84d1c, src/property_list_service.c:210, 240), which
// CoreFoundation opens with a fixed prolog (CF dc54c6b, CFPropertyList.c:677-678).
const (
	remotePairingSignature = "RPPairing"
	lockdownReplySignature = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist"
	lockdownLengthSize     = 4
)

// remotepairingd listens on a port iOS assigns from 49152 upward (siboot
// 585b32a, minis/README.md:220-225), and lockdownd on 62078 (libimobiledevice
// 0d84d1c, src/lockdown.c:621).
const devicePairingMinPort = 49152

type streamSignature struct {
	offset    int
	signature string
	head      [lockdownLengthSize + len(lockdownReplySignature)]byte
	length    int
	excluded  bool
}

func (s *streamSignature) matches(data []byte) bool {
	if s.excluded {
		return false
	}
	s.length += copy(s.head[s.length:], data)
	if s.length <= s.offset {
		return false
	}
	head := s.head[s.offset:s.length]
	length := min(len(head), len(s.signature))
	s.excluded = string(head[:length]) != s.signature[:length]
	return !s.excluded && length == len(s.signature)
}

type devicePairingInspector struct {
	forward streamSignature
	reverse streamSignature
}

func newDevicePairingInspector() tun.Inspector {
	return &devicePairingInspector{
		forward: streamSignature{signature: remotePairingSignature},
		reverse: streamSignature{offset: lockdownLengthSize, signature: lockdownReplySignature},
	}
}

func (i *devicePairingInspector) InspectForward(data []byte) tun.InspectAction {
	return i.inspect(&i.forward, data)
}

func (i *devicePairingInspector) InspectReverse(data []byte) tun.InspectAction {
	return i.inspect(&i.reverse, data)
}

func (i *devicePairingInspector) inspect(stream *streamSignature, data []byte) tun.InspectAction {
	if stream.matches(data) {
		return tun.InspectReject
	}
	if i.forward.excluded && i.reverse.excluded {
		return tun.InspectAccept
	}
	return tun.InspectContinue
}

package elf2macho

import (
	"bytes"
	"debug/elf"
	"debug/macho"
	"encoding/binary"
	"io"
	"math/bits"
	"slices"
	"strconv"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
)

type Platform uint32

const (
	PlatformMacOS        Platform = 1
	PlatformIOS          Platform = 2
	PlatformIOSSimulator Platform = 7
)

type Target struct {
	Platform       Platform
	MinimumVersion Version
	SDKVersion     Version
}

type Version struct {
	Major uint32
	Minor uint32
}

func (v Version) encode() uint32 {
	return v.Major<<16 | v.Minor<<8
}

const (
	loadCommandBuildVersion = 0x32

	sectionText = 1
	sectionData = 2
	sectionBSS  = 3

	sectionAttributesText = 0x80000400
	sectionZeroFill       = 1

	symbolExternal        = 0x01
	symbolSection         = 0x0e
	symbolPrivateExternal = 0x10

	relocationUnsigned         = 0
	relocationSubtractor       = 1
	relocationBranch26         = 2
	relocationPage21           = 3
	relocationPageOffset12     = 4
	relocationGOTLoadPage21    = 5
	relocationGOTLoadPageOff12 = 6
	relocationAddend           = 10

	anchorStride = 1 << 22
)

type buildVersionCommand struct {
	Cmd      macho.LoadCmd
	Len      uint32
	Platform uint32
	MinOS    uint32
	SDK      uint32
	NumTools uint32
}

type machoRelocation struct {
	Address uint32
	Info    uint32
}

type Object struct {
	image           *image
	names           bytes.Buffer
	symbols         []macho.Nlist64
	localCount      int
	definedCount    int
	textRelocations []machoRelocation
	dataRelocations []machoRelocation
}

func Convert(reader io.ReaderAt, exports []string) (*Object, error) {
	source, err := loadImage(reader)
	if err != nil {
		return nil, err
	}
	fixups, err := source.relocate()
	if err != nil {
		return nil, err
	}
	object := &Object{image: source}
	object.names.WriteByte(0)
	anchors := make(map[uint64]uint32)
	for _, bounds := range []region{source.text, {source.data.start, source.bss.end}} {
		for address := bounds.start; address < bounds.end; address += anchorStride {
			anchors[address] = object.addSymbol("lkernel_"+strconv.FormatUint(address, 16), symbolSection, address)
		}
	}
	for _, symbol := range source.symbols {
		if elf.ST_TYPE(symbol.Info) == elf.STT_FUNC && symbol.Section != elf.SHN_UNDEF && !slices.Contains(exports, symbol.Name) &&
			source.text.contains(symbol.Value, 1) {
			object.addSymbol("_"+symbol.Name, symbolSection, symbol.Value)
		}
	}
	object.localCount = len(object.symbols)
	for _, name := range exports {
		index := slices.IndexFunc(source.symbols, func(symbol elf.Symbol) bool {
			return symbol.Name == name && symbol.Section != elf.SHN_UNDEF && elf.ST_BIND(symbol.Info) != elf.STB_LOCAL
		})
		if index == -1 || !source.text.contains(source.symbols[index].Value, 1) {
			return nil, E.New("missing kernel function: ", name)
		}
		object.addSymbol("_"+name, symbolSection|symbolExternal|symbolPrivateExternal, source.symbols[index].Value)
	}
	object.definedCount = len(object.symbols)
	hosts := make(map[string]uint32)
	for _, entry := range fixups {
		_, loaded := hosts[entry.host]
		if entry.host != "" && !loaded {
			hosts[entry.host] = object.addSymbol("_"+entry.host, symbolExternal, 0)
		}
	}
	for _, entry := range fixups {
		object.addFixup(entry, anchors, hosts)
	}
	return object, nil
}

func (o *Object) addSymbol(name string, kind uint8, address uint64) uint32 {
	symbol := macho.Nlist64{Name: uint32(o.names.Len()), Type: kind}
	o.names.WriteString(name)
	o.names.WriteByte(0)
	if kind&symbolSection != 0 {
		symbol.Value = address - o.image.text.start
		switch {
		case address >= o.image.bss.start:
			symbol.Sect = sectionBSS
		case address >= o.image.data.start:
			symbol.Sect = sectionData
		default:
			symbol.Sect = sectionText
		}
	}
	o.symbols = append(o.symbols, symbol)
	return uint32(len(o.symbols) - 1)
}

func (i *image) anchor(address uint64) uint64 {
	start, end := i.text.start, i.text.end
	if address >= i.data.start {
		start, end = i.data.start, i.bss.end
	}
	return start + (min(max(address, start), end-1)-start)/anchorStride*anchorStride
}

func (o *Object) addFixup(entry fixup, anchors map[uint64]uint32, hosts map[string]uint32) {
	content := o.image.content[entry.address-o.image.text.start:]
	relocations, start := &o.textRelocations, o.image.text.start
	if entry.address >= o.image.data.start {
		relocations, start = &o.dataRelocations, o.image.data.start
	}
	symbol, loaded := hosts[entry.host]
	var addend uint64
	if !loaded {
		anchor := o.image.anchor(entry.target)
		symbol = anchors[anchor]
		addend = entry.target - anchor
	}
	add := func(symbol uint32, kind uint32, length uint32, pcRelative uint32, external uint32) {
		*relocations = append(*relocations, machoRelocation{
			Address: uint32(entry.address - start),
			Info:    symbol&0xffffff | pcRelative<<24 | length<<25 | external<<27 | kind<<28,
		})
	}
	switch entry.kind {
	case fixupPointer:
		binary.LittleEndian.PutUint64(content, addend)
		add(symbol, relocationUnsigned, 3, 0, 1)
	case fixupDifference32, fixupDifference64:
		anchor := o.image.anchor(entry.address)
		addend -= entry.address - anchor
		length := uint32(2)
		if entry.kind == fixupDifference64 {
			length = 3
			binary.LittleEndian.PutUint64(content, addend)
		} else {
			binary.LittleEndian.PutUint32(content, uint32(addend))
		}
		add(anchors[anchor], relocationSubtractor, length, 0, 1)
		add(symbol, relocationUnsigned, length, 0, 1)
	case fixupBranch:
		add(symbol, relocationBranch26, 2, 1, 1)
	case fixupPage:
		if addend != 0 {
			add(uint32(addend), relocationAddend, 2, 0, 0)
		}
		add(symbol, relocationPage21, 2, 1, 1)
	case fixupPageOffset:
		add(symbol, relocationPageOffset12, 2, 0, 1)
	case fixupGOTPage:
		add(symbol, relocationGOTLoadPage21, 2, 1, 1)
	case fixupGOTPageOffset:
		add(symbol, relocationGOTLoadPageOff12, 2, 0, 1)
	}
}

func sectionName(name string) (result [16]byte) {
	copy(result[:], name)
	return
}

func (o *Object) Encode(target Target) []byte {
	const (
		segmentSize  = 72 + 3*80
		buildSize    = 24
		symtabSize   = 24
		dysymtabSize = 80
		commandsSize = segmentSize + buildSize + symtabSize + dysymtabSize
	)
	base := o.image.text.start
	align := uint32(bits.TrailingZeros64(o.image.align))
	textSize := o.image.text.end - base
	dataSize := o.image.data.end - o.image.data.start
	textOffset := uint32(imageAlign)
	dataOffset := textOffset + uint32(o.image.data.start-base)
	textRelocationOffset := dataOffset + uint32(dataSize)
	dataRelocationOffset := textRelocationOffset + uint32(len(o.textRelocations)*8)
	symbolOffset := dataRelocationOffset + uint32(len(o.dataRelocations)*8)
	stringOffset := symbolOffset + uint32(len(o.symbols)*16)

	var output bytes.Buffer
	write := func(values ...any) {
		for _, value := range values {
			common.Must(binary.Write(&output, binary.LittleEndian, value))
		}
	}
	write(
		macho.FileHeader{
			Magic: macho.Magic64,
			Cpu:   macho.CpuArm64,
			Type:  macho.TypeObj,
			Ncmd:  4,
			Cmdsz: commandsSize,
		},
		uint32(0),
		macho.Segment64{
			Cmd:     macho.LoadCmdSegment64,
			Len:     segmentSize,
			Memsz:   o.image.bss.end - base,
			Offset:  uint64(textOffset),
			Filesz:  uint64(textRelocationOffset - textOffset),
			Maxprot: 7,
			Prot:    7,
			Nsect:   3,
		},
		macho.Section64{
			Name:   sectionName("__kernel_text"),
			Seg:    sectionName("__TEXT"),
			Size:   textSize,
			Offset: textOffset,
			Align:  align,
			Reloff: textRelocationOffset,
			Nreloc: uint32(len(o.textRelocations)),
			Flags:  sectionAttributesText,
		},
		macho.Section64{
			Name:   sectionName("__data"),
			Seg:    sectionName("__KERNEL"),
			Addr:   o.image.data.start - base,
			Size:   dataSize,
			Offset: dataOffset,
			Align:  align,
			Reloff: dataRelocationOffset,
			Nreloc: uint32(len(o.dataRelocations)),
		},
		macho.Section64{
			Name:  sectionName("__bss"),
			Seg:   sectionName("__KERNEL"),
			Addr:  o.image.bss.start - base,
			Size:  o.image.bss.end - o.image.bss.start,
			Align: align,
			Flags: sectionZeroFill,
		},
		buildVersionCommand{
			Cmd:      loadCommandBuildVersion,
			Len:      buildSize,
			Platform: uint32(target.Platform),
			MinOS:    target.MinimumVersion.encode(),
			SDK:      target.SDKVersion.encode(),
		},
		macho.SymtabCmd{
			Cmd:     macho.LoadCmdSymtab,
			Len:     symtabSize,
			Symoff:  symbolOffset,
			Nsyms:   uint32(len(o.symbols)),
			Stroff:  stringOffset,
			Strsize: uint32(o.names.Len()),
		},
		macho.DysymtabCmd{
			Cmd:        macho.LoadCmdDysymtab,
			Len:        dysymtabSize,
			Nlocalsym:  uint32(o.localCount),
			Iextdefsym: uint32(o.localCount),
			Nextdefsym: uint32(o.definedCount - o.localCount),
			Iundefsym:  uint32(o.definedCount),
			Nundefsym:  uint32(len(o.symbols) - o.definedCount),
		},
		make([]byte, int(textOffset)-32-commandsSize),
		o.image.content,
		o.textRelocations,
		o.dataRelocations,
		o.symbols,
		o.names.Bytes(),
	)
	return output.Bytes()
}

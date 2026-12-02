package elf2macho

import (
	"cmp"
	"debug/elf"
	"encoding/binary"
	"io"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
)

const (
	imageAlign = 0x4000
	hostPrefix = "swipterm_host_"
)

type region struct {
	start uint64
	end   uint64
}

func (r region) contains(address uint64, size uint64) bool {
	return address >= r.start && address <= r.end && size <= r.end-address
}

type image struct {
	text        region
	data        region
	bss         region
	align       uint64
	content     []byte
	symbols     []elf.Symbol
	relocations []relocation
}

type relocation struct {
	address uint64
	kind    elf.R_AARCH64
	symbol  elf.Symbol
	addend  int64
}

func loadImage(reader io.ReaderAt) (*image, error) {
	file, err := elf.NewFile(reader)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	if file.Class != elf.ELFCLASS64 || file.Data != elf.ELFDATA2LSB || file.Machine != elf.EM_AARCH64 || file.Type == elf.ET_REL {
		return nil, E.New("not a linked little-endian AArch64 ELF: ", file.Machine, " ", file.Type)
	}
	result := &image{align: imageAlign}
	err = result.loadSections(file)
	if err != nil {
		return nil, err
	}
	result.symbols, err = file.Symbols()
	if err != nil {
		return nil, err
	}
	err = result.loadRelocations(file)
	if err != nil {
		return nil, err
	}
	return result, nil
}

func (i *image) loadSections(file *elf.File) error {
	var sections []*elf.Section
	for _, section := range file.Sections {
		if section.Flags&elf.SHF_ALLOC != 0 && section.Size > 0 {
			sections = append(sections, section)
		}
	}
	slices.SortStableFunc(sections, func(left *elf.Section, right *elf.Section) int {
		return cmp.Compare(left.Addr, right.Addr)
	})
	regions := []*region{&i.text, &i.data, &i.bss}
	current := -1
	var previousEnd uint64
	for _, section := range sections {
		index := 1
		if section.Flags&elf.SHF_EXECINSTR != 0 {
			index = 0
		} else if section.Type == elf.SHT_NOBITS {
			index = 2
		}
		if section.Addr < previousEnd {
			return E.New("section ", section.Name, " overlaps the preceding section")
		}
		previousEnd = section.Addr + section.Size
		if index < current || index > current+1 {
			return E.New("section ", section.Name, " breaks the executable, data, NOBITS order")
		}
		if index != current {
			regions[index].start = section.Addr
			current = index
		}
		regions[index].end = previousEnd
		i.align = max(i.align, section.Addralign)
	}
	if current != 2 {
		return E.New("missing executable, data or NOBITS sections")
	}
	if i.align&(i.align-1) != 0 || i.align > 0x8000 {
		return E.New("unsupported section alignment: ", hexadecimal(i.align))
	}
	for _, start := range []uint64{i.text.start, i.data.start, i.bss.start} {
		if start%i.align != 0 {
			return E.New("image region at ", hexadecimal(start), " is not aligned to ", hexadecimal(i.align))
		}
	}
	if i.data.start == i.text.end {
		return E.New("the end of the executable sections is indistinguishable from the start of the data sections")
	}
	if i.bss.start-i.data.end >= i.align {
		return E.New("NOBITS sections must directly follow the data sections")
	}
	i.data.end = i.bss.start
	i.bss.end = (i.bss.end + imageAlign - 1) &^ (imageAlign - 1)
	i.content = make([]byte, i.data.end-i.text.start)
	for _, section := range sections {
		if section.Type == elf.SHT_NOBITS {
			continue
		}
		offset := section.Addr - i.text.start
		_, err := section.ReadAt(i.content[offset:offset+section.Size], 0)
		if err != nil {
			return E.Cause(err, "read section ", section.Name)
		}
	}
	return nil
}

func (i *image) loadRelocations(file *elf.File) error {
	found := false
	for _, section := range file.Sections {
		if section.Type == elf.SHT_REL {
			return E.New("unsupported relocation section: ", section.Name)
		}
		if section.Type != elf.SHT_RELA || section.Flags&elf.SHF_ALLOC != 0 {
			continue
		}
		if int(section.Info) >= len(file.Sections) || file.Sections[section.Info].Flags&elf.SHF_ALLOC == 0 {
			continue
		}
		found = true
		data, err := section.Data()
		if err != nil {
			return E.Cause(err, "read section ", section.Name)
		}
		for ; len(data) >= 24; data = data[24:] {
			info := binary.LittleEndian.Uint64(data[8:])
			entry := relocation{
				address: binary.LittleEndian.Uint64(data),
				kind:    elf.R_AARCH64(elf.R_TYPE64(info)),
				addend:  int64(binary.LittleEndian.Uint64(data[16:])),
			}
			if entry.kind == elf.R_AARCH64_NONE || entry.kind == elf.R_AARCH64_NULL {
				continue
			}
			index := elf.R_SYM64(info)
			if index == 0 || int(index) > len(i.symbols) {
				return E.New("relocation at ", hexadecimal(entry.address), " has no symbol")
			}
			entry.symbol = i.symbols[index-1]
			if entry.symbol.Name == "" && elf.ST_TYPE(entry.symbol.Info) == elf.STT_SECTION && int(entry.symbol.Section) < len(file.Sections) {
				entry.symbol.Name = file.Sections[entry.symbol.Section].Name
			}
			i.relocations = append(i.relocations, entry)
		}
	}
	if !found {
		return E.New("no relocations, link with --emit-relocs")
	}
	slices.SortStableFunc(i.relocations, func(left relocation, right relocation) int {
		return cmp.Compare(left.address, right.address)
	})
	return nil
}

func (i *image) symbolRegion(symbol elf.Symbol) (*region, error) {
	inImage := symbol.Value >= i.text.start && symbol.Value <= i.bss.end
	if symbol.Section == elf.SHN_ABS {
		if inImage {
			return nil, E.New("absolute symbol ", symbol.Name, " lies inside the image, define it inside a section")
		}
		return nil, nil
	}
	if !inImage {
		return nil, E.New("symbol ", symbol.Name, " is outside the image")
	}
	if symbol.Value < i.data.start {
		return &i.text, nil
	}
	return &i.data, nil
}

func isHost(symbol elf.Symbol) bool {
	return symbol.Section == elf.SHN_UNDEF && strings.HasPrefix(symbol.Name, hostPrefix)
}

func hexadecimal(value uint64) string {
	return "0x" + strconv.FormatUint(value, 16)
}

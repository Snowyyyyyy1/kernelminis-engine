package cpio

import (
	"fmt"
	"io"
)

const (
	Directory = 0o040000
	Regular   = 0o100000
	firstNode = 721
)

type Entry struct {
	Name string
	Mode uint32
	Data []byte
}

func Write(writer io.Writer, entries []Entry, mtime int64) error {
	for index, entry := range append(entries, Entry{Name: "TRAILER!!!"}) {
		node, links := uint32(firstNode+index), uint32(1)
		switch {
		case entry.Mode == 0:
			node, mtime = 0, 0
		case entry.Mode&Directory != 0:
			links = 2
		}
		header := fmt.Sprintf("070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%s\x00",
			node, entry.Mode, 0, 0, links, mtime, len(entry.Data), 0, 0, 0, 0, len(entry.Name)+1, 0, entry.Name)
		_, err := io.WriteString(writer, header+padding(len(header)))
		if err != nil {
			return err
		}
		_, err = writer.Write(entry.Data)
		if err != nil {
			return err
		}
		_, err = io.WriteString(writer, padding(len(entry.Data)))
		if err != nil {
			return err
		}
	}
	return nil
}

func padding(length int) string {
	return "\x00\x00\x00"[:(4-length%4)%4]
}

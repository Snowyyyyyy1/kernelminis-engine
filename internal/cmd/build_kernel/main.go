package main

import (
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	kernelRepository = "https://github.com/swipt-automation/swipterm-kernel.git"
	kernelCommit     = "217ecfa85c7730195051a93d58754278c0726a55"
	defconfigPath    = "arch/swipterm/configs/container_defconfig"
	headerPath       = "arch/swipterm/include/asm/host.h"
	outputPath       = "build/vmlinux"
	headerOutputPath = "build/asm/host.h"

	packagePath        = "internal/cmd/build_kernel"
	builderPath        = "build/build_kernel"
	containerName      = "swipterm-kernel"
	containerDirectory = "/src"
)

var configLine = regexp.MustCompile(`^(?:(CONFIG_[A-Za-z0-9_]+)=.*|# (CONFIG_[A-Za-z0-9_]+) is not set)$`)

func main() {
	var err error
	if runtime.GOOS == "linux" {
		err = build()
	} else {
		err = buildInContainer()
	}
	if err != nil {
		log.Fatal(err)
	}
}

func buildInContainer() error {
	directory, err := os.Getwd()
	if err != nil {
		return err
	}
	compile := exec.Command("go", "build", "-o", builderPath, "./"+packagePath)
	compile.Env = append(os.Environ(), "GOOS=linux", "GOARCH="+runtime.GOARCH, "CGO_ENABLED=0")
	for _, command := range []*exec.Cmd{
		compile,
		exec.Command("docker", "build", "-t", containerName, packagePath),
		exec.Command("docker", "run", "--rm",
			"-v", directory+":"+containerDirectory,
			"-v", containerName+":/root/.cache",
			"-w", containerDirectory,
			containerName, containerDirectory+"/"+builderPath),
	} {
		err = tool.Run(command)
		if err != nil {
			return err
		}
	}
	return nil
}

func build() error {
	cache, err := os.UserCacheDir()
	if err != nil {
		return err
	}
	work := filepath.Join(cache, "swipterm-kernel")
	source := filepath.Join(work, "linux-"+kernelCommit)
	makefile := filepath.Join(source, "Makefile")
	info, err := os.Stat(makefile)
	if err != nil {
		err = fetchSource(work, source)
		if err == nil {
			info, err = os.Stat(makefile)
		}
		if err != nil {
			return err
		}
	}
	output := filepath.Join(work, "build")
	arguments := []string{
		"-C", source, "O=" + output, "ARCH=swipterm", "LLVM=1",
		"CLANG_TARGET_FLAGS_swipterm=aarch64-linux-gnu",
		"KBUILD_BUILD_USER=swipterm", "KBUILD_BUILD_HOST=swipterm", "KBUILD_BUILD_VERSION=1",
		"KBUILD_BUILD_TIMESTAMP=" + info.ModTime().UTC().Format(time.UnixDate),
		"-s", "-j" + strconv.Itoa(runtime.NumCPU()),
	}
	err = tool.Run(exec.Command("make", append(arguments, "container_defconfig")...))
	if err != nil {
		return err
	}
	err = verifyConfig(filepath.Join(source, defconfigPath), filepath.Join(output, ".config"))
	if err != nil {
		return err
	}
	err = tool.Run(exec.Command("make", append(arguments, "vmlinux")...))
	if err != nil {
		return err
	}
	err = tool.CopyFile(filepath.Join(output, "vmlinux"), outputPath, 0o644)
	if err != nil {
		return err
	}
	return tool.CopyFile(filepath.Join(source, headerPath), headerOutputPath, 0o644)
}

func configSymbol(line string) string {
	match := configLine.FindStringSubmatch(line)
	if match == nil {
		return ""
	}
	if match[1] != "" {
		return match[1]
	}
	return match[2]
}

func verifyConfig(requestedPath string, resolvedPath string) error {
	requestedBytes, err := os.ReadFile(requestedPath)
	if err != nil {
		return err
	}
	resolvedBytes, err := os.ReadFile(resolvedPath)
	if err != nil {
		return err
	}
	resolved := make(map[string]string)
	for line := range strings.SplitSeq(string(resolvedBytes), "\n") {
		symbol := configSymbol(line)
		if symbol != "" {
			resolved[symbol] = line
		}
	}
	var mismatches []string
	for line := range strings.SplitSeq(string(requestedBytes), "\n") {
		symbol := configSymbol(line)
		if symbol == "" {
			continue
		}
		have, exists := resolved[symbol]
		if have == line || (!exists && strings.HasPrefix(line, "#")) {
			continue
		}
		if !exists {
			have = "absent"
		}
		mismatches = append(mismatches, "requested "+line+", resolved "+have)
	}
	if len(mismatches) > 0 {
		return E.New("kernel configuration mismatch:\n", strings.Join(mismatches, "\n"))
	}
	return nil
}

func fetchSource(work string, source string) error {
	repository := filepath.Join(work, "linux.git")
	_, err := os.Stat(repository)
	if err != nil {
		err = tool.Run(exec.Command("git", "init", "--quiet", "--bare", repository))
		if err != nil {
			return err
		}
	}
	err = tool.Run(exec.Command("git", "-C", repository, "fetch", "--quiet", "--depth", "1", kernelRepository, kernelCommit))
	if err != nil {
		return err
	}
	temporary := source + ".partial"
	err = os.RemoveAll(temporary)
	if err == nil {
		err = os.MkdirAll(temporary, 0o755)
	}
	if err != nil {
		return err
	}
	archive := exec.Command("git", "-C", repository, "archive", "--format=tar", kernelCommit)
	archive.Stderr = os.Stderr
	extract := exec.Command("tar", "-x", "-C", temporary)
	extract.Stderr = os.Stderr
	extract.Stdin, err = archive.StdoutPipe()
	if err != nil {
		return err
	}
	err = archive.Start()
	if err != nil {
		return err
	}
	err = E.Errors(extract.Run(), archive.Wait())
	if err != nil {
		return E.Cause(err, "extract ", kernelCommit)
	}
	err = os.RemoveAll(source)
	if err != nil {
		return err
	}
	return os.Rename(temporary, source)
}

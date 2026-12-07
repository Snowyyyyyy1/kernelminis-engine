package libswipterm

import (
	"context"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/hex"
	"errors"
	"hash"
	"io"
	"net/http"
	"net/http/httptrace"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
)

const (
	userAgent        = "SwiptermKit/1.0"
	idleTimeout      = 60 * time.Second
	readBufferSize   = 64 << 10
	progressInterval = 100 * time.Millisecond
)

var httpClient = func() *http.Client {
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.TLSHandshakeTimeout = 0
	return &http.Client{Transport: transport}
}()

type HTTPRequest struct {
	request     *http.Request
	cancel      context.CancelCauseFunc
	idle        *time.Timer
	errorNumber int32
}

func NewHTTPRequest(link string) (*HTTPRequest, error) {
	ctx, cancel := context.WithCancelCause(context.Background())
	request, err := http.NewRequestWithContext(ctx, http.MethodGet, link, nil)
	if err != nil {
		cancel(err)
		return nil, err
	}
	request.Header.Set("User-Agent", userAgent)
	r := &HTTPRequest{request: request, cancel: cancel}
	r.idle = time.AfterFunc(idleTimeout, func() {
		cancel(context.DeadlineExceeded)
	})
	r.idle.Stop()
	return r, nil
}

func (r *HTTPRequest) SetMethod(method string) {
	r.request.Method = method
}

func (r *HTTPRequest) SetHeader(name string, value string) {
	r.request.Header.Set(name, value)
}

func (r *HTTPRequest) Execute() (*HTTPResponse, error) {
	request := r.request.WithContext(httptrace.WithClientTrace(r.request.Context(), &httptrace.ClientTrace{
		GotConn: func(httptrace.GotConnInfo) {
			r.idle.Reset(idleTimeout)
		},
	}))
	r.idle.Reset(idleTimeout)
	response, err := httpClient.Do(request)
	r.idle.Stop()
	if err != nil {
		return nil, err
	}
	headerNames := make([]string, 0, len(response.Header))
	for name := range response.Header {
		headerNames = append(headerNames, name)
	}
	slices.Sort(headerNames)
	return &HTTPResponse{request: r, response: response, headerNames: headerNames}, nil
}

func (r *HTTPRequest) Cancel() {
	r.cancel(context.Canceled)
}

func (r *HTTPRequest) TimedOut() bool {
	return errors.Is(context.Cause(r.request.Context()), context.DeadlineExceeded)
}

func (r *HTTPRequest) ErrorNumber() int32 {
	return r.errorNumber
}

func (r *HTTPRequest) fileError(err error) error {
	if errno, ok := errors.AsType[syscall.Errno](err); ok {
		r.errorNumber = int32(errno)
	}
	return err
}

type HTTPDownloadHandler interface {
	Progress(written int64, total int64)
}

type HTTPResponse struct {
	request     *HTTPRequest
	response    *http.Response
	headerNames []string
}

func (r *HTTPResponse) StatusCode() int32 {
	return int32(r.response.StatusCode)
}

func (r *HTTPResponse) URL() string {
	return r.response.Request.URL.String()
}

func (r *HTTPResponse) HeaderCount() int32 {
	return int32(len(r.headerNames))
}

func (r *HTTPResponse) HeaderName(index int32) string {
	return r.headerNames[index]
}

func (r *HTTPResponse) HeaderValue(index int32) string {
	return strings.Join(r.response.Header[r.headerNames[index]], ", ")
}

func (r *HTTPResponse) ReadAll() ([]byte, error) {
	defer r.Close()
	return io.ReadAll(idleReader{r})
}

// A free function exposes the NSError out parameter to Swift even when an empty slice bridges to nil.
func ReadHTTPResponseBody(response *HTTPResponse) ([]byte, error) {
	return response.ReadAll()
}

func (r *HTTPResponse) Download(destination string, digest string, size int64, handler HTTPDownloadHandler) error {
	defer r.Close()
	var (
		hasher   hash.Hash
		expected []byte
	)
	if digest != "" {
		algorithm, encoded, _ := strings.Cut(digest, ":")
		switch algorithm {
		case "sha256":
			hasher = sha256.New()
		case "sha512":
			hasher = sha512.New()
		default:
			return E.New("unsupported digest algorithm: ", algorithm)
		}
		var err error
		expected, err = hex.DecodeString(encoded)
		if err != nil || len(expected) != hasher.Size() {
			return E.New("invalid digest: ", digest)
		}
	}
	file, err := os.CreateTemp(filepath.Dir(destination), "."+filepath.Base(destination)+".*")
	if err != nil {
		return r.request.fileError(err)
	}
	err = r.transfer(file, hasher, size, handler)
	if err == nil && size >= 0 {
		var info os.FileInfo
		info, err = file.Stat()
		if err == nil && info.Size() != size {
			err = E.New("downloaded size ", info.Size(), " does not match expected size ", size)
		}
	}
	if err == nil && hasher != nil && !slices.Equal(hasher.Sum(nil), expected) {
		err = E.New("downloaded content does not match digest ", digest)
	}
	err = E.Append(err, file.Close(), func(err error) error {
		return r.request.fileError(E.Cause(err, "close ", file.Name()))
	})
	if err == nil {
		err = os.Rename(file.Name(), destination)
		if err != nil {
			err = r.request.fileError(err)
		}
	}
	if err != nil {
		os.Remove(file.Name())
	}
	return err
}

func (r *HTTPResponse) transfer(file *os.File, hasher hash.Hash, size int64, handler HTTPDownloadHandler) error {
	buffer := make([]byte, readBufferSize)
	total := r.response.ContentLength
	if size >= 0 {
		total = size
	}
	var (
		written  int64
		reported time.Time
	)
	for {
		n, err := idleReader{r}.Read(buffer)
		if n > 0 {
			_, writeErr := file.Write(buffer[:n])
			if writeErr != nil {
				return r.request.fileError(writeErr)
			}
			if hasher != nil {
				hasher.Write(buffer[:n])
			}
			written += int64(n)
			if size >= 0 && written > size {
				return E.New("download exceeds expected size ", size)
			}
			if time.Since(reported) >= progressInterval {
				reported = time.Now()
				handler.Progress(written, total)
			}
		}
		if errors.Is(err, io.EOF) {
			handler.Progress(written, total)
			return nil
		}
		if err != nil {
			return err
		}
	}
}

func (r *HTTPResponse) Close() {
	r.request.Cancel()
	r.response.Body.Close()
}

type idleReader struct {
	response *HTTPResponse
}

func (r idleReader) Read(buffer []byte) (int, error) {
	r.response.request.idle.Reset(idleTimeout)
	n, err := r.response.response.Body.Read(buffer)
	r.response.request.idle.Stop()
	return n, err
}

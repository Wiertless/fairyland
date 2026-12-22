# Go: build and run a program with goroutines, net, net/http, os/exec and signals; go test; cgo
. "$(dirname "$0")/lib2.sh"
export GOCACHE=$D/cache GOPATH=$D/gopath GOTOOLCHAIN=local GOPROXY=off GOTELEMETRY=off
mkdir app; cd app
cat > main.go <<'M'
package main

import (
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"time"
)

func check(err error) {
	if err != nil {
		panic(err)
	}
}

func sum() int {
	var wg sync.WaitGroup
	ch := make(chan int, 16)
	for i := 1; i <= 1000; i++ {
		wg.Add(1)
		go func() { defer wg.Done(); ch <- i }()
	}
	go func() { wg.Wait(); close(ch) }()
	s := 0
	for v := range ch {
		s += v
	}
	return s
}

// busy goroutines without calls: the collector has to preempt them with signals
func preempt() string {
	runtime.GOMAXPROCS(4)
	var stop sync.WaitGroup
	done := make(chan bool)
	for i := 0; i < 4; i++ {
		stop.Add(1)
		go func() {
			defer stop.Done()
			x := 0
			for {
				select {
				case <-done:
					return
				default:
				}
				for j := 0; j < 1000000; j++ {
					x += j
				}
			}
		}()
	}
	var keep [][]byte
	for i := 0; i < 200; i++ {
		keep = append(keep[:0], make([]byte, 1<<20))
		if i%20 == 0 {
			runtime.GC()
		}
	}
	close(done)
	stop.Wait()
	return "gc"
}

func echo(network, addr string) string {
	l, err := net.Listen(network, addr)
	check(err)
	defer l.Close()
	go func() {
		c, err := l.Accept()
		check(err)
		io.Copy(c, c)
		c.Close()
	}()
	c, err := net.DialTimeout(network, l.Addr().String(), 10*time.Second)
	check(err)
	defer c.Close()
	fmt.Fprint(c, "echo-"+network)
	b := make([]byte, len("echo-"+network))
	_, err = io.ReadFull(c, b)
	check(err)
	return string(b)
}

func web() string {
	l, err := net.Listen("tcp", "127.0.0.1:0")
	check(err)
	go http.Serve(l, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { fmt.Fprint(w, "path ", r.URL.Path) }))
	r, err := http.Get("http://" + l.Addr().String() + "/x")
	check(err)
	b, err := io.ReadAll(r.Body)
	check(err)
	return string(b)
}

func sub() string {
	c := exec.Command("sh", "-c", "tr a-z A-Z; exit 3")
	c.Stdin = strings.NewReader("piped")
	out, err := c.Output()
	var codes []string
	codes = append(codes, string(out), fmt.Sprint(err))
	var wg sync.WaitGroup
	var mu sync.Mutex
	n := 0
	for i := 0; i < 20; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if exec.Command("true").Run() == nil {
				mu.Lock()
				n++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	_, err = exec.Command("/nonexistent").Output()
	return strings.Join(codes, " ") + fmt.Sprint(" ", n, " ", err != nil)
}

func sig() string {
	ch := make(chan os.Signal, 1)
	signal.Notify(ch, syscall.SIGUSR1)
	check(syscall.Kill(os.Getpid(), syscall.SIGUSR1))
	select {
	case s := <-ch:
		return s.String()
	case <-time.After(10 * time.Second):
		return "no signal"
	}
}

func crash() string {
	defer func() { recover() }()
	var p *int
	fmt.Println(*p)
	return "no"
}

func main() {
	fmt.Println(sum(), preempt())
	fmt.Println(echo("tcp", "127.0.0.1:0"), echo("unix", os.Args[1]))
	fmt.Println(web())
	fmt.Println(sub())
	fmt.Println(sig())
	crash()
	exe, err := os.Executable()
	check(err)
	fmt.Println("recovered", exe[strings.LastIndex(exe, "/")+1:])
}
M
cat > main_test.go <<'M'
package main

import "testing"

func TestSum(t *testing.T) {
	if sum() != 500500 {
		t.Fatal("sum")
	}
}
M
printf 'module app\n\ngo 1.22\n' > go.mod
want='500500 gc
echo-tcp echo-unix
path /x
PIPED exit status 3 20 true
user defined signal 1
recovered app'
chk build timeout 600 go build -o app .
is run "$want" timeout 60 ./app "$D/us"
is run-static "500500 gc" sh -c 'CGO_ENABLED=0 timeout 500 go build -o static . && timeout 60 ./static "'"$D"'/us2" | head -1'
is test 'ok' sh -c 'timeout 300 go test ./... > t.log 2>&1 && grep -q "^ok.*app" t.log && echo ok || cat t.log'
mkdir ../cgo; cd ../cgo
cat > main.go <<'M'
package main

/*
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
static int twice(int x) { return 2 * x; }
*/
import "C"
import "fmt"

func main() { fmt.Println("cgo", C.twice(21)) }
M
printf 'module c\n\ngo 1.22\n' > go.mod
is cgo 'cgo 42' sh -c 'CGO_ENABLED=1 timeout 300 go run .'
finish

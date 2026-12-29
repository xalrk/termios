// A multi-threaded Go program's exit status reaches its parent. Go's
// os.Exit calls exit_group from whichever thread runs the goroutine; a Go
// compiler that reported errors exited 1 natively but 0 under iSH.
package main

import (
	"fmt"
	"os"
	"runtime"
	"sync"
	"time"
)

func main() {
	runtime.GOMAXPROCS(4)
	var wg sync.WaitGroup
	sum := make([]uint64, 8)
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			deadline := time.Now().Add(200 * time.Millisecond)
			for time.Now().Before(deadline) {
				sum[i]++
			}
		}(i)
	}
	done := make(chan struct{})
	go func() {
		wg.Wait()
		fmt.Println("go-exit: exiting with 1")
		os.Exit(1)
	}()
	<-done
}

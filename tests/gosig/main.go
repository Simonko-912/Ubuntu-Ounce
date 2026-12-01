// SPDX-License-Identifier: MIT
//
// gosig: the Go runtime's use of signals and child processes, as a Go
// program meets them under ubuntu-ounce (tests/go-signals-test.sh runs it
// under plain qemu-aarch64 first, then under the loader):
//
//	gosig preempt   two goroutines spin with no call while main sleeps:
//	                main runs again only when the scheduler preempts one
//	                of them asynchronously (SIGURG, whose handler moves the
//	                pc to asyncPreempt and returns through rt_sigreturn)
//	gosig coop      the same with calls in the loops (preemption at their
//	                prologues: what GODEBUG=asyncpreemptoff=1 relies on)
//	gosig notify    os/signal: SIGUSR1 to the process, SIGHUP to a thread
//	gosig child     os/exec: a child's exit status, a killed child (Go's
//	                pidfds: CLONE_PIDFD or pidfd_open, waitid(P_PIDFD),
//	                pidfd_send_signal), SIGCHLD with signal.Notify
//	gosig pipe      a write to a pipe nobody reads: EPIPE, and SIGPIPE
//	                caught with signal.Notify
//	gosig storm     os/exec children eight at a time for 4 s: each exit is
//	                a SIGCHLD that the runtime's handler (SA_RESTART, every
//	                signal blocked inside) takes on a thread in futex or
//	                waitid, often as another one's handler returns (a call
//	                to make again, and a second signal first)
//	gosig all       all of them
//
// Prints "ok NAME" or "FAIL NAME: why" for each, then "gosig: all ok".
package main

import (
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"sync"
	"syscall"
	"time"
)

var failed int

func report(name string, ok bool, why string) {
	if ok {
		fmt.Printf("ok   %s\n", name)
	} else {
		failed++
		fmt.Printf("FAIL %s: %s\n", name, why)
	}
}

var sink [4]uint64

func spinTight(i int) {
	for {
		sink[i]++ // no call: no point where the goroutine could stop by itself
	}
}

//go:noinline
func step(i int) { sink[i]++ }

func spinCalls(i int) {
	for {
		step(i) // a call: its prologue checks for a preemption request
	}
}

func preempt(tight bool) {
	name := "preempt"
	if !tight {
		name = "coop"
	}
	runtime.GOMAXPROCS(2)
	base := 0
	if !tight {
		base = 2
	}
	for i := 0; i < 2; i++ {
		if tight {
			go spinTight(base + i)
		} else {
			go spinCalls(base + i)
		}
	}
	start := time.Now()
	time.Sleep(50 * time.Millisecond)
	d := time.Since(start)
	report(name, d < 5*time.Second, fmt.Sprintf("main ran again only after %v", d))
}

func notify() {
	c := make(chan os.Signal, 4)
	signal.Notify(c, syscall.SIGUSR1, syscall.SIGHUP)
	defer signal.Stop(c)
	syscall.Kill(os.Getpid(), syscall.SIGUSR1)
	got := ""
	select {
	case s := <-c:
		got = s.String()
	case <-time.After(5 * time.Second):
	}
	report("notify-process", got == "user defined signal 1", "got "+got)
	syscall.Tgkill(os.Getpid(), syscall.Gettid(), syscall.SIGHUP)
	got = ""
	select {
	case s := <-c:
		got = s.String()
	case <-time.After(5 * time.Second):
	}
	report("notify-thread", got == "hangup", "got "+got)
}

func child() {
	c := make(chan os.Signal, 4)
	signal.Notify(c, syscall.SIGCHLD)
	defer signal.Stop(c)
	err := exec.Command("/usr/bin/sh", "-c", "exit 7").Run()
	ee, isExit := err.(*exec.ExitError)
	report("child-status", isExit && ee.ExitCode() == 7, fmt.Sprintf("err %v", err))
	cmd := exec.Command("/usr/bin/sleep", "30")
	if err := cmd.Start(); err != nil {
		report("child-kill", false, err.Error())
		return
	}
	time.Sleep(100 * time.Millisecond)
	cmd.Process.Signal(syscall.SIGTERM)
	err = cmd.Wait()
	st, _ := cmd.ProcessState.Sys().(syscall.WaitStatus)
	report("child-kill", st.Signaled() && st.Signal() == syscall.SIGTERM, fmt.Sprintf("err %v", err))
	got := false
	select {
	case <-c:
		got = true
	case <-time.After(5 * time.Second):
	}
	report("child-sigchld", got, "no SIGCHLD")
}

func pipe() {
	c := make(chan os.Signal, 1)
	signal.Notify(c, syscall.SIGPIPE)
	defer signal.Stop(c)
	r, w, err := os.Pipe()
	if err != nil {
		report("pipe", false, err.Error())
		return
	}
	r.Close()
	_, err = w.Write([]byte("x"))
	w.Close()
	report("pipe-epipe", err != nil, "the write succeeded")
	// (os/signal sees a SIGPIPE on a descriptor other than 1 and 2 only
	// when Notify asked for it: then it is delivered, not fatal.)
	got := false
	select {
	case <-c:
		got = true
	case <-time.After(2 * time.Second):
	}
	report("pipe-sigpipe", got, "no SIGPIPE")
}

func storm() {
	n := 0
	end := time.Now().Add(4 * time.Second)
	for time.Now().Before(end) {
		var wg sync.WaitGroup
		errs := make(chan error, 8)
		for i := 0; i < 8; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				if err := exec.Command("/usr/bin/true").Run(); err != nil {
					errs <- err
				}
			}()
		}
		wg.Wait()
		select {
		case err := <-errs:
			report("storm", false, fmt.Sprintf("after %d children: %v", n, err))
			return
		default:
		}
		n += 8
	}
	report("storm", n > 0, "no child ran")
}

func main() {
	mode := "all"
	if len(os.Args) > 1 {
		mode = os.Args[1]
	}
	switch mode {
	case "notify":
		notify()
	case "child":
		child()
	case "pipe":
		pipe()
	case "coop":
		preempt(false)
	case "preempt":
		preempt(true)
	case "storm":
		storm()
	case "all":
		notify()
		child()
		pipe()
		preempt(false)
		preempt(true)
		storm()
	default:
		fmt.Println("no such case")
		os.Exit(2)
	}
	if failed > 0 {
		fmt.Printf("gosig: %d failed\n", failed)
		os.Exit(1)
	}
	if mode == "all" {
		fmt.Println("gosig: all ok")
	}
	os.Exit(0)
}

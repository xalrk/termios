# The two ways to let a stream of small writes come together.
import sys
p='fs/pipe.c'; s=open(p).read()
def rep(a,b):
    global s
    assert s.count(a)==1,a
    s=s.replace(a,b)
rep('static bool wait_spin(struct pipe *pipe, cond_t *cond) {\n','static __thread struct pipe *streaming;\nstatic bool wait_spin(struct pipe *pipe, cond_t *cond) {\n')
if sys.argv[1]=='sleep':
    rep('task_signal_pending(current)))\n        return true;\n','task_signal_pending(current)))\n        return true;\n    if (streaming == pipe)\n        return true;\n')
else:
    rep('    spin_for_notify(cond, seen);\n','''    if (streaming == pipe) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        do {
            for (int i = 0; i < 16; i++) spin_pause();
            clock_gettime(CLOCK_MONOTONIC, &b);
        } while ((b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec < %s);
    }
    spin_for_notify(cond, seen);
''' % sys.argv[1])
rep('''        unlock(&pipe->lock);
    }
    return done;
}

static ssize_t pipe_write(struct fd *fd, const void *buf, size_t size) {
''','''        unlock(&pipe->lock);
    }
    streaming = pipe;
    return done;
}

static ssize_t pipe_write(struct fd *fd, const void *buf, size_t size) {
    streaming = NULL;
''')
open(p,'w').write(s)

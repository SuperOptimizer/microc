# term.py ROWS COLS KEYS COMMAND...: run COMMAND at a terminal of that size (a pseudo-terminal that is its controlling
# terminal), type KEYS at it (groups separated by "|", each sent when the program has been quiet for a moment; \r \e
# \x03 and the like as Python writes them), and print what it wrote to the terminal, then "EXIT status" on a line.
import fcntl, os, pty, select, struct, sys, termios, time
rows, cols, keys = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
pid, fd = pty.fork()
if pid == 0:
    # (the size is set before the program starts: set from outside, it could arrive after the first screen and draw it twice)
    fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    os.execvp(sys.argv[4], sys.argv[4:])
out = b""
def quiet(limit):
    global out
    end = time.time() + limit
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.25)
        if not r:
            return True
        try:
            d = os.read(fd, 65536)
        except OSError:
            return False
        if not d:
            return False
        out += d
    return True
alive = quiet(10)
for group in (keys.split("|") if keys else []):
    if not alive:
        break
    os.write(fd, group.encode().decode("unicode_escape").encode("latin-1"))
    alive = quiet(10)
status = None
for i in range(60):
    p, st = os.waitpid(pid, os.WNOHANG)
    if p:
        status = os.waitstatus_to_exitcode(st)
        break
    if not quiet(0.25):
        time.sleep(0.1)   # (the terminal is closed a moment before the status is there)
if status is None:
    os.kill(pid, 9)
    os.waitpid(pid, 0)
    status = "killed"
quiet(0.3)
sys.stdout.buffer.write(out + b"\nEXIT " + str(status).encode() + b"\n")

# winenv.sh: read by win.sh and winself.sh, which run Windows programs from WSL or from Git Bash on Windows. Sets
#   W         a directory on a Windows drive, as this shell names it (WIN_DIR, or win/t in the user's own directory)
#   WINPATH   the PATH those programs get: the shell and the tools made in $W/bin, Windows, this shell's tools
case $(uname -sr) in
MINGW*|MSYS*|CYGWIN*) W=${WIN_DIR:-$(cygpath -u "$USERPROFILE")/win/t}; WINROOT=/c;;
*icrosoft*) W=${WIN_DIR:-/mnt/c/Users/$(basename "$(wslpath "$(cmd.exe /c 'echo %USERPROFILE%' 2>/dev/null | tr -d '\r')")")/win/t}; WINROOT=/mnt/c;;
*) echo "tests/win*.sh: neither WSL nor Windows (Git Bash)"; exit 1;;
esac
WINPATH=$W/bin:$WINROOT/Windows/System32:/usr/bin:/bin

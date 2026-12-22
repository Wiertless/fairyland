# venv + pip install of small pure-Python wheels from PyPI (one with a console script)
. "$(dirname "$0")/lib.sh"
export HOME=$D PIP_DISABLE_PIP_VERSION_CHECK=1
is venv 'True' sh -c 'python3 -m venv v && v/bin/python -c "import sys; print(sys.prefix != sys.base_prefix)"'
is pip-install ok sh -c 'v/bin/pip install -q --default-timeout 30 --only-binary :all: six==1.17.0 cowsay==6.1 > log 2>&1 && echo ok || cat log'
is import '1.17.0' v/bin/python -c 'import six; print(six.__version__)'
is console-script '1' sh -c 'v/bin/cowsay -t moo | grep -c "| moo |"'
is pip-list '2' sh -c 'v/bin/pip list 2>/dev/null | grep -cE "^(six +1.17.0|cowsay +6.1)"'
finish

# ubuntu-ounce: bash writes each command to its history as it runs (history
# -a before every prompt), not only when the shell exits. ubuntu-ounce may quit,
# or the game be closed from HOME, with the shell still running: whatever
# happens, the history up to the last command is in ~/.bash_history. Exported,
# so that the shells started from this one (xterm's, su's) do the same.
case ";${PROMPT_COMMAND:-};" in
    *"history -a"*) ;;
    *) export PROMPT_COMMAND="history -a${PROMPT_COMMAND:+; $PROMPT_COMMAND}" ;;
esac

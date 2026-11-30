# arch-ounce: Arch Linux ARM running under kaiHEN on a Switch 2.
export PS1='[\u@\h \W]\$ '
alias ls='ls --color=auto'
# glycin (GTK's image loader) runs its decoders without its bubblewrap
# sandbox: there are no namespaces here. bwrap says so and glycin finds that
# out by itself, but at the cost of one bwrap start in every program.
export GLYCIN_DISABLE_SANDBOX=i-know-the-risks

# The programs the tests need, in one folder (put its bin first on PATH):
#   nix build -f tests/test-tools.nix -o SOMEWHERE
# The nixpkgs is the one in this repository's flake.lock.
let
  locked = (builtins.fromJSON (builtins.readFile ../flake.lock)).nodes.nixpkgs.locked;
  nixpkgs = fetchTarball {
    url = "https://github.com/${locked.owner}/${locked.repo}/archive/${locked.rev}.tar.gz";
    sha256 = locked.narHash;
  };
in
{ pkgs ? import nixpkgs { system = "x86_64-linux"; } }:
let
  tools = [
    { pkg = pkgs.pipewire; names = [ "pipewire" "pipewire-pulse" ]; }
    { pkg = pkgs.wireplumber; names = [ "wireplumber" ]; }
    { pkg = pkgs.pulseaudio; names = [ "pactl" "pacat" "parec" ]; }
    { pkg = pkgs.dbus; names = [ "dbus-run-session" "dbus-daemon" ]; }
    { pkg = pkgs.bubblewrap; names = [ "bwrap" ]; }
    { pkg = pkgs.python3; names = [ "python3" ]; }
  ];
in
pkgs.runCommand "sonobus-test-tools" { } ''
  mkdir -p $out/bin $out/share
  ${pkgs.lib.concatMapStrings (t:
    pkgs.lib.concatMapStrings (n: "ln -s ${t.pkg}/bin/${n} $out/bin/${n}\n") t.names) tools}
  ln -s ${pkgs.dbus}/share/dbus-1 $out/share/dbus-1
''

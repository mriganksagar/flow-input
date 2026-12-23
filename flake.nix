{
  description = "Control an Android tablet by pushing the pointer through a screen edge";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  outputs = { self, nixpkgs }:
    let
      each = nixpkgs.lib.genAttrs [ "x86_64-linux" "aarch64-linux" ];
    in {
      packages = each (system:
        let pkgs = nixpkgs.legacyPackages.${system}; in {
          default = pkgs.stdenv.mkDerivation {
            pname = "flow-input";
            version = "0.1.0";
            src = pkgs.lib.fileset.toSource {
              root = ./.;
              fileset = pkgs.lib.fileset.unions [ ./src ./Makefile ];
            };
            nativeBuildInputs = with pkgs; [ pkg-config wayland-scanner makeWrapper ];
            buildInputs = with pkgs; [ wayland wayland-protocols wlr-protocols ];
            makeFlags = [ "PREFIX=$(out)" ];
            # Programs it runs. Suffix: an adb you already have wins, because two
            # different adb versions keep restarting each other's server.
            postInstall = ''
              wrapProgram $out/bin/flow-input --suffix PATH : ${
                pkgs.lib.makeBinPath (with pkgs; [ android-tools avahi gnugrep bash ])
              }
            '';
            meta.mainProgram = "flow-input";
          };
        });

      # programs.flow-input.enable = true; installs it with a user service.
      nixosModules.default = { config, lib, pkgs, ... }:
        let cfg = config.programs.flow-input; in {
          options.programs.flow-input = {
            enable = lib.mkEnableOption "flow-input, tablet control from the screen edge";
            package = lib.mkOption {
              type = lib.types.package;
              default = self.packages.${pkgs.stdenv.hostPlatform.system}.default;
              description = "The flow-input package to use.";
            };
          };
          config = lib.mkIf cfg.enable {
            environment.systemPackages = [ cfg.package ];
            # finds the tablet's changing wireless-debugging port
            services.avahi = { enable = true; nssmdns4 = lib.mkDefault true; };
            systemd.user.services.flow-input = {
              description = "Control the tablet from the screen edge";
              partOf = [ "graphical-session.target" ];
              after = [ "graphical-session.target" ];
              # Started by the compositor once WAYLAND_DISPLAY is imported.
              path = [ "/run/current-system/sw" ]; # adb, mmsg
              serviceConfig = {
                ExecStart = "${lib.getExe cfg.package} --verbose";
                Restart = "on-failure";
                RestartSec = 3;
                # adb's shared server may be our child; leave it running
                KillMode = "process";
              };
            };
          };
        };

      devShells = each (system: {
        default = nixpkgs.legacyPackages.${system}.mkShell {
          inputsFrom = [ self.packages.${system}.default ];
        };
      });
    };
}

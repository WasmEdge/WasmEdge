{
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-24.05";
    flake-utils.url = "github:numtide/flake-utils";
    # This is the tree-sitter runtime. The evaluator fetches it, so that the
    # sealed build sandbox gets it through FETCHCONTENT_SOURCE_DIR. The sandbox
    # then does not clone it at configure time. Keep this rev equal to the rev
    # in lib/wat/CMakeLists.txt, which is the commit of v0.26.13.
    tree-sitter-src = {
      url = "github:tree-sitter/tree-sitter/d97971e24500218865c05ed1febdee2acf41bae1";
      flake = false;
    };
  };

  outputs = { self, nixpkgs, flake-utils, tree-sitter-src }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs { inherit system; };
        llvmPackages = pkgs.llvmPackages_18;
        openssl_3_5 = pkgs.openssl_3_3.overrideAttrs (_: rec {
          version = "3.5.10";
          src = pkgs.fetchurl {
            url = "https://github.com/openssl/openssl/releases/download/openssl-${version}/openssl-${version}.tar.gz";
            sha256 = "809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03";
          };
          patches = [ ];
        });

        wasmedge_buildInputs = with pkgs; [
          cmake
          llvmPackages.clang-unwrapped
          llvmPackages.lld
          llvmPackages.llvm
          pkg-config
          libxml2
          spdlog
        ] ++ pkgs.lib.optionals (system == "x86_64-darwin" || system == "aarch64-darwin") [
          pkgs.darwin.apple_sdk.frameworks.Foundation
        ];
        wasmedge = pkgs.stdenv.mkDerivation {
          name = "wasmedge";
          version = "0.14.0";
          src = ./.;

          buildInputs = wasmedge_buildInputs;
          cmakeFlags = [
            "-DCMAKE_BUILD_TYPE=Debug"
            "-DWASMEDGE_BUILD_PLUGINS=OFF"
            "-DWASMEDGE_BUILD_TESTS=OFF"
            "-DWASMEDGE_USE_LLVM=ON"
            "-DFETCHCONTENT_SOURCE_DIR_TREESITTER=${tree-sitter-src}"
          ];
        };
      in with pkgs; rec {
        packages = { wasmedge = wasmedge; };
        packages.default = packages.wasmedge;
        devShells.default = mkShell {
          buildInputs = [
            wasmedge
            ninja
            gcovr
            openssl_3_5
          ] ++ wasmedge_buildInputs;

          LIBCLANG_PATH = "${llvmPackages.libclang.lib}/lib";
        };
      });
}

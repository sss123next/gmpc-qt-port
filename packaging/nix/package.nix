{ stdenv, cmake, pkg-config, qt6, libmpdclient, curl, openssl, sqlite, taglib, src }:

let
  # Единственный источник версии — CMakeLists.txt (project(VERSION ...)).
  cmakeLists = builtins.readFile (src + "/CMakeLists.txt");
  version = builtins.head (builtins.match
    ".*project\\(gmpc-qt VERSION ([0-9]+\\.[0-9]+\\.[0-9]+).*" cmakeLists);
in
stdenv.mkDerivation {
  pname = "gmpc-qt";
  inherit version src;

  nativeBuildInputs = [ cmake pkg-config qt6.wrapQtAppsHook ];

  buildInputs = [
    qt6.qtbase
    qt6.qtsvg
    qt6.qttools
    libmpdclient
    curl
    openssl
    sqlite
    taglib
  ];

  meta.mainProgram = "gmpc-qt";
}

# SPDX-License-Identifier: MIT
# The compiled-in roots, for licenses.nix.
{
  pname = "mozilla-ca-roots";
  version = builtins.head (builtins.match "# Mozilla NSS ([0-9.]+) .*"
    # The first line only: std::regex overflows the stack on the whole file.
    (builtins.substring 0 60 (builtins.readFile ./mozilla-roots.pem)));
  license = "MPL-2.0";
  src = ./mozilla-roots.pem;
}

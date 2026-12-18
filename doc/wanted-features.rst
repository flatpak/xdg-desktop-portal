..
   SPDX-License-Identifier: LGPL-2.1-or-later
   SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors

Wanted Features
===============

This page lists new portals and new features for existing portals that the
major desktop environments (GNOME, KDE) agree should be added. It serves as a
shared reference for contributors looking for impactful work and for desktop
developers coordinating on new interfaces.

Items on this list have rough consensus between desktop environments but do not
yet have a finalized interface. Contributors interested in working on any of
these are encouraged to open a
`discussion <https://github.com/flatpak/xdg-desktop-portal/discussions>`__
to coordinate the design.

New portals from this list will typically go through the
:doc:`experimental portals <experimental-portals>` process before being
promoted to stable.

New Portals
-----------

Credentials
^^^^^^^^^^^
A portal for FIDO2 and passkey operations.

Audio
^^^^^
A portal for audio input and output streams, rather than for enumerating or
managing audio devices. It would hand applications direct access to a PipeWire
socket for playback and capture.

Network
^^^^^^^
A portal for granting network access, rather than for network configuration or
management. It would control whether an application can reach the internet or
the local network, and allow it to bind specific ports.

VPN
^^^
A portal for VPN configuration and management.

Contacts
^^^^^^^^
A portal for read-only access to the user's address book. It would allow
retrieving all contacts in a paginated fashion or querying them by filter,
without giving applications direct access to the underlying database.

Bluetooth
^^^^^^^^^
A portal for the Bluetooth operations applications actually need, namely BLE
advertisement, BLE scanning and RFCOMM communication, giving them controlled
access to these without broad system permissions.

Autofill/Password managers
^^^^^^^^^^^^^^^^^^^^^^^^^^
A portal that lets applications integrate with the system password manager
to store and retrieve credentials and to offer autofill, so secrets stay
managed by a trusted component rather than each application.

Writing Assistance
^^^^^^^^^^^^^^^^^^
A portal exposing system-provided writing assistance such as spell checking,
grammar checking and related text services to sandboxed applications.

hidraw devices
^^^^^^^^^^^^^^
A portal for granting access to raw HID (``hidraw``) devices, allowing
applications to talk to peripherals such as gaming devices and custom
hardware that is not covered by higher-level device APIs.

Serial devices
^^^^^^^^^^^^^^
A portal for accessing serial ports (``tty``/USB serial devices), enabling
use cases like flashing firmware and communicating with microcontrollers and
embedded hardware.

Downloads File Access
^^^^^^^^^^^^^^^^^^^^^^
A portal for granting applications access to the user's downloads directory, so
they can read and write downloaded files without access to the rest of the home
directory.

Extension Manager
^^^^^^^^^^^^^^^^^
A portal that lets applications manage their own Flatpak extensions, for example
to install optional components on demand. See the
`Flatpak PR <https://github.com/flatpak/flatpak/pull/6628>`__.

SpokenLanguage
^^^^^^^^^^^^^^
A portal exposing system-provided speech recognition to sandboxed applications.

New Features for Existing Portals
---------------------------------

Neighbouring files
^^^^^^^^^^^^^^^^^^
When a file is opened through the :doc:`OpenURI <doc-org.freedesktop.portal.OpenURI>`
or file chooser portals, grant access to related files next to it (for example
a video and its external subtitle file, or a document and its sidecar
resources) without a separate prompt for each one.


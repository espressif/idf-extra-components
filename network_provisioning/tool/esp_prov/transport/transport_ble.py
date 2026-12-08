# SPDX-FileCopyrightText: 2018-2023 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
#

from . import ble_cli
from .transport import Transport

DEFAULT_BLE_ADAPTER = 'hci0'


class Transport_BLE(Transport):
    def __init__(self, service_uuid, nu_lookup, ble_adapter=DEFAULT_BLE_ADAPTER,
                 required_names=None):
        self.nu_lookup = nu_lookup
        # Endpoints the device must expose for the discovered table to be trusted.
        # Defaults to every name in nu_lookup; a caller that can cope with a
        # reduced endpoint table passes a shorter list.
        if required_names is None:
            required_names = nu_lookup.keys()
        self.required_names = list(required_names)
        self.service_uuid = service_uuid
        self.name_uuid_lookup = None
        self.endpoints_discovered = False
        self.ble_adapter = ble_adapter
        # Expect service UUID like '0000ffff-0000-1000-8000-00805f9b34fb'
        for name in nu_lookup.keys():
            # Calculate characteristic UUID for each endpoint
            nu_lookup[name] = service_uuid[:4] + '{:02x}'.format(
                int(nu_lookup[name], 16) & int(service_uuid[4:8], 16)) + service_uuid[8:]

        # Get BLE client module
        self.cli = ble_cli.get_client()

    async def connect(self, devname):
        # Use client to connect to BLE device and bind to service
        if not await self.cli.connect(devname=devname, iface=self.ble_adapter,
                                      chrc_names=self.required_names,
                                      fallback_srv_uuid=self.service_uuid):
            raise RuntimeError('Failed to initialize transport')

        # Irrespective of provided parameters, let the client
        # generate a lookup table by reading advertisement data
        # and characteristic user descriptors
        self.name_uuid_lookup = self.cli.get_nu_lookup()
        self.endpoints_discovered = self.name_uuid_lookup is not None

        # If that doesn't work, use the lookup table provided as parameter
        if self.name_uuid_lookup is None:
            self.name_uuid_lookup = self.nu_lookup
            # Check if expected characteristics are provided by the service
            for name in self.required_names:
                if not self.cli.has_characteristic(self.name_uuid_lookup[name]):
                    raise RuntimeError(f"'{name}' endpoint not found")

    def has_endpoint(self, ep_name):
        # Only the discovered table says anything about the device. The fallback
        # table is this client's own guess, so report "unknown" instead of it.
        if not self.endpoints_discovered:
            return None
        return ep_name in self.name_uuid_lookup

    async def disconnect(self):
        await self.cli.disconnect()

    async def send_data(self, ep_name, data):
        # Write (and read) data to characteristic corresponding to the endpoint
        if ep_name not in self.name_uuid_lookup.keys():
            raise RuntimeError(f'Invalid endpoint: {ep_name}')
        return await self.cli.send_data(self.name_uuid_lookup[ep_name], data)

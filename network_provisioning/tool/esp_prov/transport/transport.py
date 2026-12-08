# SPDX-FileCopyrightText: 2018-2022 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
#

# Base class for protocomm transport

import abc


class Transport():

    @abc.abstractmethod
    def send_session_data(self, data):
        pass

    @abc.abstractmethod
    def send_config_data(self, data):
        pass

    def has_endpoint(self, ep_name):
        # Transports that cannot enumerate the device's endpoints assume any
        # endpoint may be present.
        return True

    async def disconnect(self):
        pass

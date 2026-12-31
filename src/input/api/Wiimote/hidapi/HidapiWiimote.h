#pragma once

#include <api/Wiimote/WiimoteDevice.h>

class HidapiWiimote : public WiimoteDevice {
public:
    HidapiWiimote(struct SDL_hid_device* dev, std::string_view path);
    ~HidapiWiimote() override;

    bool write_data(const std::vector<uint8> &data) override;
    std::optional<std::vector<uint8>> read_data() override;
    bool operator==(const WiimoteDevice& o) const override;
    const std::string& path() const noexcept { return m_path; }

    static std::vector<WiimoteDevicePtr> get_devices(const std::vector<std::string>& already_open_paths = {});

private:
    struct SDL_hid_device* m_handle;
    const std::string m_path;

};

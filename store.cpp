/*
This file creates a store file (data.bin unless changed)
and stores key-value pairs in it.

Theoretically, all KV pairs are stored in single line
so no \n manipulation or single byte offsets are required. 

std::binary is required when initialising file streams 
on windows for accurate byte counts (\r\n problem).
*/

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iosfwd>
#include <iostream>
#include <istream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <system_error>
#include <utility>


class KVStore {
private:
    std::string filename;
    struct ValueMeta {
        std::uintmax_t bytePos;
        std::uint32_t valLen;
    };
    enum class EntryType : std::uint8_t { Set = 1, Delete = 0 };
    std::unordered_map<std::string, ValueMeta> lookup; 
    std::uintmax_t lastGoodByte = 0;

    std::uint32_t crc32(const std::string& data) {
        std::uint32_t crc = 0xFFFFFFFFu;
        for (unsigned char byte : data) {
            crc ^= byte;
            for (int i = 0; i < 8; ++i)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        return ~crc;
    }


public:
    /* 
    constructor warms up the lookup table and keeps
    tracking lastGoodByte after every succesful
    KV pair read.  
    */ 
    KVStore(const std::string& filename) : filename(filename) {
        const std::uintmax_t fileSize = getFileBytes();
        
        // enclosure closes file before resizing to avoid runtime errors as file goes out of scope
        {
            std::ifstream file(this->filename, std::ios::binary);
            if (!file) {
                if (std::filesystem::exists(this->filename)) throw std::runtime_error("ERR: cannot open" + this->filename);
                return;
            }

            while (this->lastGoodByte < fileSize) {
                std::uintmax_t pos = this->lastGoodByte;

                // 1. read CRC
                std::uint32_t fileCrc;
                if (!file.read(reinterpret_cast<char*>(&fileCrc), sizeof(fileCrc))) break;
                pos += sizeof(fileCrc);

                std::string buf;

                // 2. read type
                std::uint8_t rawType = 0;
                if (!file.read(reinterpret_cast<char*>(&rawType), sizeof(rawType))) break;
                buf.append(reinterpret_cast<char*>(&rawType), sizeof(rawType));
                pos += sizeof(rawType);

                // 3. check & read keyLen
                std::uint32_t keyLen = 0;
                if (fileSize - pos < sizeof(keyLen)) break; 
                if (!file.read(reinterpret_cast<char*>(&keyLen), sizeof(keyLen))) break;
                buf.append(reinterpret_cast<char*>(&keyLen), sizeof(keyLen));
                pos += sizeof(keyLen);

                // 4. check & read valLen
                std::uint32_t valLen = 0;
                if (fileSize - pos < sizeof(valLen)) break;
                if (!file.read(reinterpret_cast<char*>(&valLen), sizeof(valLen))) break;
                buf.append(reinterpret_cast<char*>(&valLen), sizeof(valLen));
                pos += sizeof(valLen);
                
                // 5. check & read key
                if (fileSize - pos < keyLen) break;
                std::string key(keyLen, '\0');
                if (!file.read(key.data(), keyLen)) break;
                buf.append(key);
                pos += keyLen;

                // 6. check & read value
                if (fileSize - pos < valLen) break;
                std::string value(valLen, '\0');
                const std::uintmax_t valPosition = pos;
                if (!file.read(value.data(), valLen)) break;
                buf.append(value);
                pos += valLen;

                // COMPARE: fileCrc with calculated crc
                if (fileCrc != crc32(buf)) {
                    if (pos == fileSize) break;   // bad last entry, truncate it
                    throw std::runtime_error("ERR: CRC mismatch at byte " + std::to_string(this->lastGoodByte));
                } 
                
                // perform operations as per SET or DELETE
                if (rawType == static_cast<uint8_t>(EntryType::Set)) {
                    lookup[key] = {valPosition, valLen};
                } else if (rawType == static_cast<uint8_t>(EntryType::Delete)) {
                    lookup.erase(key);
                } else {
                    throw std::runtime_error("ERR: unknown TYPE found: " + std::to_string(rawType));
                }
                
                // update lastGoodByte
                this->lastGoodByte = pos;
            }
        }

        if (this->lastGoodByte < fileSize) {
            std::filesystem::resize_file(this->filename, this->lastGoodByte);
        }
    }

    std::uintmax_t getFileBytes() const {
        if (!std::filesystem::exists(this->filename)) return 0;
        return std::filesystem::file_size(filename);
    }

    bool writeKeyValue(const std::string &key, const std::string &value) {
        // 1. initialise ofstream in binary, append mode
        std::ofstream file(this->filename, std::ios::binary | std::ios::app);
        if (!file) return false;

        std::uint32_t keyLen = static_cast<uint32_t>(key.size());
        std::uint32_t valLen = static_cast<uint32_t>(value.size());

        // 2. append type, keyLen, valLen, key, value in a string buf and run crc
        std::string buf;
        const EntryType type = EntryType::Set;
        buf.append(reinterpret_cast<const char*>(&type), sizeof(type));
        buf.append(reinterpret_cast<const char*>(&keyLen), sizeof(keyLen));
        buf.append(reinterpret_cast<const char*>(&valLen), sizeof(valLen));
        buf.append(key);
        buf.append(value);

        auto crc = crc32(buf);

        // 3. write crc32 + buf 
        file.write(reinterpret_cast<const char*>(&crc), sizeof(crc));
        file.write(buf.data(), buf.size());
        
        file.close(); // force flush buffer
        bool isOk = !file.fail();

        if (isOk) {
            const std::uintmax_t shiftOffset = sizeof(crc) + sizeof(type) + sizeof(keyLen) + sizeof(valLen) + keyLen;  
            lookup[key] = {this->lastGoodByte + shiftOffset, valLen};
            this->lastGoodByte += shiftOffset + valLen;
        } else {
            std::filesystem::resize_file(this->filename, this->lastGoodByte);
        }

        return isOk;
    }

    std::optional<std::string> readKeyValue(const std::string& key) const {
        auto it = lookup.find(key);
        if (it == lookup.end()) return std::nullopt;

        std::ifstream file(this->filename, std::ios::binary);
        if (!file) return std::nullopt;

        const ValueMeta& meta = it->second;
        file.seekg(static_cast<std::streamoff>(meta.bytePos), std::ios::beg);

        std::string result(meta.valLen, '\0');
        if (!file.read(result.data(), meta.valLen)) return std::nullopt;

        return result;
    }

    bool removeKey(const std::string& key) {
        if (lookup.find(key) == lookup.end()) return false;

        std::ofstream file(this->filename, std::ios::binary | std::ios::app);
        if (!file) return false;

        const EntryType type = EntryType::Delete;
        const std::uint32_t keyLen = static_cast<std::uint32_t>(key.size());
        const std::uint32_t valLen = 0;

        std::string buf;
        buf.append(reinterpret_cast<const char*>(&type), sizeof(type));
        buf.append(reinterpret_cast<const char*>(&keyLen), sizeof(keyLen));
        buf.append(reinterpret_cast<const char*>(&valLen), sizeof(valLen));
        buf.append(key);

        const std::uint32_t crc = crc32(buf);
        file.write(reinterpret_cast<const char*>(&crc), sizeof(crc));
        file.write(buf.data(), buf.size());
        file.close();

        if (file.fail()) {
            std::filesystem::resize_file(this->filename, this->lastGoodByte);
            return false;
        }

        lookup.erase(key);
        this->lastGoodByte += sizeof(crc) + buf.size();
        return true;
    }

    bool compact() {
        const std::string tempName = this->filename + ".compact";
        std::unordered_map<std::string, ValueMeta> newLookup;
        std::uintmax_t newOffset = 0;

        std::ofstream temp(tempName, std::ios::binary | std::ios::trunc);
        if (!temp) return false;

        bool isOk = true;
        for (const auto& [key, meta] : lookup) {
            const auto value = readKeyValue(key);
            if (!value) { isOk = false; break; }

            const EntryType type = EntryType::Set;
            const std::uint32_t keyLen = static_cast<std::uint32_t>(key.size());
            const std::uint32_t valLen = meta.valLen;

            std::string buf;
            buf.append(reinterpret_cast<const char*>(&type), sizeof(type));
            buf.append(reinterpret_cast<const char*>(&keyLen), sizeof(keyLen));
            buf.append(reinterpret_cast<const char*>(&valLen), sizeof(valLen));
            buf.append(key);
            buf.append(*value);

            const std::uint32_t crc = crc32(buf);
            temp.write(reinterpret_cast<const char*>(&crc), sizeof(crc));
            temp.write(buf.data(), buf.size());

            const std::uintmax_t valPosition =
                newOffset + sizeof(crc) + sizeof(type) + sizeof(keyLen) + sizeof(valLen) + keyLen;
            newLookup[key] = {valPosition, valLen};
            newOffset = valPosition + valLen;
        }
        temp.close();
        if (temp.fail()) isOk = false;

        std::error_code ec;
        if (isOk) {
            std::filesystem::rename(tempName, this->filename, ec);
            if (ec) isOk = false;
        }
        if (!isOk) {
            std::filesystem::remove(tempName, ec);
            return false;
        }

        lookup = std::move(newLookup);
        this->lastGoodByte = newOffset;
        return true;
    }
};

int main() {
    KVStore kvstore("data.bin");
    std::string line;

    while (true) {
        std::cout << "> ";
        if (!std::getline(std::cin, line)) break;

        std::istringstream iss(line);
        std::string cmd, key;
        iss >> cmd >> key;

        if (cmd.empty()) continue;

        if (cmd == "exit") break;
        
        else if (cmd == "get") {
            if (key.empty()) {
                std::cout << "Enter a key\n";
                continue;
            } 

            if (auto val = kvstore.readKeyValue(key)) {
                std::cout << *val << "\n";
            } else {
                std::cout << "(nil)\n";
            }
        }
        
        else if (cmd == "set") {
            std::string value;
            std::getline(iss >> std::ws, value);

            if (key.empty()) {
                std::cout << "Enter a key\n";
                continue;
            } 
            if (value.empty()) {
                std::cout << "Enter a value\n";
                continue;
            }

            auto initialFileSize = kvstore.getFileBytes();
    
            bool result = kvstore.writeKeyValue(key, value);
            if (!result) {
                std::cerr << "ERR: could not write data. File reverted to old size.\n";
                continue;
            }

            auto newFileSize = kvstore.getFileBytes();
            std::cout << "Write successful. " << newFileSize - initialFileSize << " bytes were written on disk." << std::endl;
        }

        else if (cmd == "delete") {
            if (key.empty()) {
                std::cout << "Enter a key\n";
            } else if (!kvstore.readKeyValue(key)) {
                std::cout << "(nil)\n";
            } else if (kvstore.removeKey(key)) {
                std::cout << "Deleted\n";
            } else {
                std::cerr << "ERR: could not delete.\n";
            }
        }

        else if (cmd == "compact") {
            const auto before = kvstore.getFileBytes();
            if (kvstore.compact()) {
                std::cout << "Compacted: " << before << " -> " << kvstore.getFileBytes() << " bytes.\n";
            } else {
                std::cerr << "ERR: compaction failed, old file kept.\n";
            }
        } 
        
        else {
            std::cout << "Unrecognized command. Valid commands are:\nset [key] [value]\nget [key]\ndelete [key]\ncompact\nexit\n";
        }
    }

    return 0;
}
#pragma once

namespace TS
{
	// A load-order independent reference to a form: "<plugin file>|<local form id hex>".
	// Everyone in the party must run the same plugins (Skyrim Together requires that
	// anyway), but this still keeps working if load-order indices differ.
	struct FormKey
	{
		std::string   file;
		RE::FormID    localID{ 0 };

		[[nodiscard]] static std::optional<FormKey> From(const RE::TESForm* a_form)
		{
			if (!a_form) {
				return std::nullopt;
			}
			const auto* file = a_form->GetFile(0);
			if (!file) {
				return std::nullopt;  // runtime-created form, not shareable
			}
			return FormKey{ std::string(file->GetFilename()), a_form->GetLocalFormID() };
		}

		template <class T>
		[[nodiscard]] T* Resolve() const
		{
			auto* handler = RE::TESDataHandler::GetSingleton();
			return handler ? handler->LookupForm<T>(localID, file) : nullptr;
		}

		[[nodiscard]] std::string ToString() const
		{
			return std::format("{}|{:X}", file, localID);
		}

		// Parses "<file>|<hex>" taken from the front of a field list.
		[[nodiscard]] static std::optional<FormKey> Parse(std::string_view a_file, std::string_view a_hex)
		{
			if (a_file.empty() || a_hex.empty()) {
				return std::nullopt;
			}
			RE::FormID id{};
			const auto [ptr, ec] = std::from_chars(a_hex.data(), a_hex.data() + a_hex.size(), id, 16);
			if (ec != std::errc{}) {
				return std::nullopt;
			}
			return FormKey{ std::string(a_file), id };
		}
	};

	// Splits on '|'. Plugin file names cannot contain '|' on Windows.
	inline std::vector<std::string_view> SplitFields(std::string_view a_text)
	{
		std::vector<std::string_view> out;
		std::size_t                   start = 0;
		while (true) {
			const auto pos = a_text.find('|', start);
			out.push_back(a_text.substr(start, pos == std::string_view::npos ? std::string_view::npos : pos - start));
			if (pos == std::string_view::npos) {
				break;
			}
			start = pos + 1;
		}
		return out;
	}

	inline std::string Lower(std::string_view a_text)
	{
		std::string out(a_text);
		std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return out;
	}
}

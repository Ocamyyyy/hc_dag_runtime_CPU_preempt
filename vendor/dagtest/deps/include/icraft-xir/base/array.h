#pragma once
#include <memory>
#include <unordered_set>
#include <icraft-xir/base/object.h>
#include <icraft-xir/base/optional.h>


namespace icraft::xir {

	namespace detail {

		template <typename T>
		class BaseArrayNode : public Object {
		public:
			BaseArrayNode() = default;

			/**
			 * @brief 构造函数（构造n个元素的Array）
			 * @param n 元素个数
			 */
			BaseArrayNode(uint64_t n) : data_(std::vector<T>(n)) {}

			/**
			 * @brief 构造函数（构造n个元素的Array，初始值为val）
			 * @param n		元素个数
			 * @param val	元素初始值
			 */
			BaseArrayNode(uint64_t n, const T& val) : data_(std::vector<T>(n, val)) {}

			/**
			 * @brief 通过索引访问元素
			 * @param index 索引
			 * @return 索引指定元素的const引用
		 	 * @throw 如果索引越界则抛出异常
			 */
			const T& operator[](size_t index) const {

				// 检查：下标越界
				ICRAFT_CHECK(index < data_.size()).append("Index {} out of bounds {}", index, data_.size());

				return *(data_.begin() + index);
			}

			/**
			 * @brief 通过索引访问元素
			 * @param index 索引
			 * @return 索引指定元素的引用
		 	 * @throw 如果索引越界则抛出异常
			 */
			T& operator[](size_t index) {

				// 检查：下标越界
				ICRAFT_CHECK(index < data_.size()).append("Index {} out of bounds {}", index, data_.size());

				return *(data_.begin() + index);
			}

			/**
			 * @brief 获取Array中指定索引的元素
			 * @param index 索引
			 * @return 索引指定的元素
			 */
			const T& at(size_t index) const {
				return data_[index];
			}

			/**
			 * @brief 获取Array中指定索引的元素
			 * @param index 索引
			 * @return 索引指定的元素
			 */
			T& at(size_t index) {
				return data_[index];
			}

		protected:
			std::vector<T> data_;
		};


		template <>
		class BaseArrayNode<bool> : public Object {
		public:
			using reference = std::vector<bool>::reference;
			using const_reference = std::vector<bool>::const_reference;

			BaseArrayNode() = default;

			/**
			 * @brief 构造函数（构造n个元素的Array）
			 * @param n 元素个数
			 */
			BaseArrayNode(uint64_t n) : data_(std::vector<bool>(n)) {}

			/**
			 * @brief 构造函数（构造n个元素的Array，初始值为val）
			 * @param n		元素个数
			 * @param val	元素初始值
			 */
			BaseArrayNode(uint64_t n, const bool& val) : data_(std::vector<bool>(n, val)) {}

			/**
			 * @brief 通过索引访问元素
			 * @param index 索引
			 * @return 索引指定元素的const引用
		 	 * @throw 如果索引越界则抛出异常
			 */
			const_reference operator[](size_t index) const {

				// 检查：下标越界
				ICRAFT_CHECK(index < data_.size()).append("Index {} out of bounds {}", index, data_.size());

				return *(data_.begin() + index);
			}

			/**
			 * @brief 通过索引访问元素
			 * @param index 索引
			 * @return 索引指定元素的引用
		 	 * @throw 如果索引越界则抛出异常
			 */
			reference operator[](size_t index) {

				// 检查：下标越界
				ICRAFT_CHECK(index < data_.size()).append("Index {} out of bounds {}", index, data_.size());

				return *(data_.begin() + index);
			}

			/**
			 * @brief 获取Array中指定索引的元素
			 * @param index 索引
			 * @return 索引指定的元素
			 */
			const_reference at(size_t index) const {
				return data_[index];
			}

			/**
			 * @brief 获取Array中指定索引的元素
			 * @param index 索引
			 * @return 索引指定的元素
			 */
			reference at(size_t index) {
				return data_[index];
			}

		protected:
			std::vector<bool> data_;
		};
	}


	/** 表达Array内容的类 */
	template <typename T>
	class ArrayNode : public detail::BaseArrayNode<T> {
	public:

		/** 底层容器类型 */
		using ContainerType = std::vector<T>;

		/** 迭代器类型 */
		using iterator = typename ContainerType::iterator;

		/** const迭代器类型 */
		using const_iterator = typename ContainerType::const_iterator;

		/** 默认构造函数 */
		ArrayNode() = default;

		/**
		 * @brief 构造函数（构造n个元素的Array）
		 * @param n 元素个数
		 */
		ArrayNode(uint64_t n) : detail::BaseArrayNode<T>(n) {}

		/**
		 * @brief 构造函数（构造n个元素的Array，初始值为val）
		 * @param n		元素个数
		 * @param val	元素初始值
		 */
		ArrayNode(uint64_t n, const T& val) : detail::BaseArrayNode<T>(n, val) {}

		/** 获取Array的大小 */
		size_t size() const {
			return this->data_.size();
		}

		/** 获取Array容量 */
		size_t capacity() const {
			return this->data_.capacity();
		}

		/** 获取Array开始的const迭代器 */
		const_iterator begin() const {
			return this->data_.begin();
		}

		/** 获取Array开始的迭代器 */
		iterator begin() {
			return this->data_.begin();
		}

		/** 获取Array结束的const迭代器 */
		const_iterator end() const {
			return this->data_.end();
		}

		/** 获取Array结束的迭代器 */
		iterator end() {
			return this->data_.end();
		}

		/** 释放所有的元素 */
		void clear() {
			this->data_.clear();
		}

		/**
		 * @brief 原地设置指定索引处的元素
		 * @param index 索引
		 * @param item 	被设置的对象
		 */
		void setItem(int64_t index, T item) {
			this->data_[index] = std::move(item);
		}

		/**
		 * @brief 构造一个ArrayNode并从其他ArrayNode复制内容
		 * @param cap	ArrayNode的容量
		 * @param from	复制源
		 * @return 复制得到的ArrayNode智能指针
		 */
		static ObjectPtr<ArrayNode> CopyFrom(int64_t cap, const ArrayNode* from) {

			// 检查：
			ICRAFT_CHECK_GE(cap, from->size()).append("ValueError: not enough capacity");

			ObjectPtr<ArrayNode> p = make_object<ArrayNode>(cap);
			std::copy_n(from->begin(), from->size(), p->begin());

			return p;
		}

		/**
		 * @brief 构造一个ArrayNode并从其他ArrayNode移动内容
		 * @param cap	ArrayNode的容量
		 * @param from	移动源
		 * @return 移动得到的ArrayNode智能指针
		 */
		static ObjectPtr<ArrayNode> MoveFrom(int64_t cap, ArrayNode* from) {

			// 检查：
			ICRAFT_CHECK_GE(cap, from->size()).append("ValueError: not enough capacity");

			ObjectPtr<ArrayNode> p = make_object<ArrayNode>(cap);
			std::copy_n(std::make_move_iterator(from->begin()), from->size(), p->begin());

			from->clear();

			return p;
		}

		/**
		 * @brief 构造一个n个元素的ArrayNode，每个元素都是val
		 * @param n		元素数量
		 * @param val	初始值
		 * @return 得到的ArrayNode智能指针
		 */
		static ObjectPtr<ArrayNode> CreateRepeated(int64_t n, const T& val) {
			return make_object<ArrayNode>(n, val);
		}

		/** 重载等于运算符 */
		bool operator==(const ArrayNode& other) const { return this->data_ == other.data_; }

		/** 重载不等于运算符 */
		bool operator!=(const ArrayNode& other) const { return this->data_ != other.data_; }

		static constexpr std::string_view type_key = "ArrayNode";

		virtual std::string_view typeKey() const override { return type_key; }

	private:
		/**
		 * @brief 创建一个指定容量的ArrayNode
		 * @param n 指定的容量
		 * @return 得到的ArrayNode的智能指针
		 */
		static ObjectPtr<ArrayNode> Empty(uint64_t n = kInitSize) {

			auto p = make_object<ArrayNode>();

			p->data_.reserve(n);

			return p;
		}

		/**
		 * @brief 使用迭代器指定的数据原地初始化指定位置的元素
		 * @param index		开始的位置
		 * @param first		开始的迭代器
		 * @param last		结束的迭代器
		 * @tparam IterType 迭代器类型
		 * @return 本身
		 */
		template <typename IterType>
		ArrayNode* initRange(int64_t index, IterType first, IterType last) {
			auto itr = this->begin() + index;
			std::copy(first, last, itr);
			return this;
		}

		/**
		 * @brief 从右向左移动元素
		 * @param dst		目标位置
		 * @param src_begin 移动的起始位置(包含)
		 * @param src_end	移动的结束位置(不含)
		 * @return 本身
		 */
		ArrayNode* moveElementsLeft(int64_t dst, int64_t src_begin, int64_t src_end) {

			auto from = this->begin() + src_begin;
			auto to = this->end() + dst;

			while (src_begin++ != src_end) {
				*to++ = std::move(*from++);
			}

			return this;
		}

		/**
		 * @brief 从左向右移动元素
		 * @param dst		目标位置
		 * @param src_begin 移动的起始位置(包含)
		 * @param src_end	移动的结束位置(不含)
		 * @return 本身
		 */
		ArrayNode* moveElementsRight(int64_t dst, int64_t src_begin, int64_t src_end) {

			auto from = this->begin() + src_end;
			auto to = this->end() + (src_end - src_begin + dst);

			while (src_begin++ != src_end) {
				*--to = std::move(*--from);
			}

			return this;
		}

		/**
		 * @brief 扩大Array
		 * @param delta 扩大的尺度
		 * @param val	默认值
		 * @return 本身
		 */
		ArrayNode* enlargeBy(int64_t delta, const T& val = T{}) {

			while (delta-- > 0) {
				this->data_.push_back(val);
			}

			return this;
		}

		/**
		 * @brief 扩大Array
		 * @param delta 扩大的尺度
		 * @return 本身
		 */
		ArrayNode* shrinkBy(int64_t delta) {

			while (delta-- > 0) {
				this->data_.pop_back();
			}

			return this;
		}


		static constexpr int64_t kInitSize = 4;
		static constexpr int64_t kIncFactor = 2;

		template <typename>
		friend class Array;
	};


	template <class _Ty, class = void>
	inline constexpr bool is_iterator_v = false;

	template <class _Ty>
	inline constexpr bool is_iterator_v<
		_Ty,
		std::void_t<typename std::iterator_traits<_Ty>::iterator_category>
	> = true;


	/// @cond
	template <typename T, typename IterType>
	struct is_valid_iterator
		: std::bool_constant<std::is_convertible_v<
		T, std::remove_cv_t<std::remove_reference_t<decltype(*std::declval<IterType>())>>>> {};


	template <typename T, typename IterType>
	struct is_valid_iterator<Optional<T>, IterType> : is_valid_iterator<T, IterType> {};


	template <typename T, typename IterType>
	inline constexpr bool is_valid_iterator_v = is_valid_iterator<T, IterType>::value;


	/**
	 * @brief 只读迭代器适配器
	 * @tparam Converter	类型转换器
	 * @tparam TIter		迭代器指向类型
	 */
	template <typename Converter, typename TIter>
	class ConstIterAdapter {
	public:
		using difference_type = typename std::iterator_traits<TIter>::difference_type;
		using value_type = const typename Converter::ResultType;
		using pointer = const typename Converter::ResultType*;
		using reference = const typename Converter::ResultType&;
		using iterator_category = typename std::iterator_traits<TIter>::iterator_category;

		explicit ConstIterAdapter() : iter_() {}

		explicit ConstIterAdapter(TIter iter) : iter_(iter) {}

		ConstIterAdapter& operator++() {
			++iter_;
			return *this;
		}

		ConstIterAdapter& operator--() {
			--iter_;
			return *this;
		}

		ConstIterAdapter operator++(int) {
			auto copy = *this;
			++iter_;
			return copy;
		}

		ConstIterAdapter operator--(int) {
			auto copy = *this;
			--iter_;
			return copy;
		}

		ConstIterAdapter& operator+=(difference_type offset) {
			iter_ += offset;
			return *this;
		}

		ConstIterAdapter operator+(difference_type offset) const {
			auto copy = *this;
			copy += offset;
			return copy;
		}

		ConstIterAdapter& operator-=(difference_type offset) {
			iter_ -= offset;
			return *this;
		}

		ConstIterAdapter operator-(difference_type offset) const {
			auto copy = *this;
			copy -= offset;
			return copy;
		}

		inline difference_type operator-(const ConstIterAdapter& rhs) const {
			return iter_ - rhs.iter_;
		}

		bool operator==(const ConstIterAdapter& other) const { return iter_ == other.iter_; }
		bool operator!=(const ConstIterAdapter& other) const { return !(*this == other); }
		bool operator<(const ConstIterAdapter& other) const { return iter_ < other.iter_; }
		bool operator>(const ConstIterAdapter& other) const { return iter_ > other.iter_; }
		value_type operator*() const { return Converter::convert(*iter_); }

		const TIter& iter() const { return iter_; }

	protected:
		TIter iter_;
	};


	/**
	 * @brief 迭代器适配器
	 * @tparam Converter	类型转换器
	 * @tparam TIter		迭代器指向类型
	 */
	template <typename Converter, typename TIter>
	class IterAdapter : public ConstIterAdapter<Converter, TIter> {
	public:
		using difference_type = typename std::iterator_traits<TIter>::difference_type;
		using value_type = typename Converter::ResultType;
		using pointer = typename Converter::ResultType*;
		using reference = typename Converter::ResultType&;
		using iterator_category = typename std::iterator_traits<TIter>::iterator_category;

		using _BaseType = ConstIterAdapter<Converter, TIter>;

		explicit IterAdapter() : _BaseType() {}

		explicit IterAdapter(TIter iter) : _BaseType(iter) {}

		explicit IterAdapter(_BaseType const_iter) : _BaseType(const_iter) {}

		IterAdapter& operator++() {
			_BaseType::operator++();
			return *this;
		}

		IterAdapter& operator--() {
			_BaseType::operator--();
			return *this;
		}

		IterAdapter operator++(int) {
			auto copy = *this;
			_BaseType::operator++();
			return copy;
		}

		IterAdapter operator--(int) {
			auto copy = *this;
			_BaseType::operator--();
			return copy;
		}

		IterAdapter& operator+=(difference_type offset) {
			_BaseType::operator+=(offset);
			return *this;
		}

		IterAdapter operator+(difference_type offset) const {
			auto copy = *this;
			copy += offset;
			return copy;
		}

		IterAdapter& operator-=(difference_type offset) {
			_BaseType::operator-=(offset);
			return *this;
		}

		IterAdapter operator-(difference_type offset) const {
			auto copy = *this;
			copy -= offset;
			return copy;
		}

		value_type operator*() const { return Converter::convert(*this->iter_); }

		inline difference_type operator-(const IterAdapter& rhs) const {
			return _BaseType::operator-(rhs);
		}
	};


	/**
	 * @brief 只读反向迭代器适配器
	 * @tparam Converter	类型转换器
	 * @tparam TIter		迭代器指向类型
	 */
	template <typename Converter, typename TIter>
	class ConstReverseIterAdapter {
	public:
		using difference_type = typename std::iterator_traits<TIter>::difference_type;
		using value_type = const typename Converter::ResultType;
		using pointer = const typename Converter::ResultType*;
		using reference = const typename Converter::ResultType&;				// NOLINT(*)
		using iterator_category = typename std::iterator_traits<TIter>::iterator_category;

		explicit ConstReverseIterAdapter() : iter_() {}

		explicit ConstReverseIterAdapter(const TIter iter) : iter_(iter) {}

		ConstReverseIterAdapter& operator++() {
			--iter_;
			return *this;
		}

		ConstReverseIterAdapter& operator--() {
			++iter_;
			return *this;
		}

		ConstReverseIterAdapter& operator++(int) {
			auto copy = *this;
			--iter_;
			return copy;
		}

		ConstReverseIterAdapter& operator--(int) {
			auto copy = *this;
			++iter_;
			return copy;
		}

		ConstReverseIterAdapter& operator+=(difference_type offset) {
			iter_ += offset;
			return *this;
		}

		ConstReverseIterAdapter operator+(difference_type offset) const {
			auto copy = *this;
			copy += offset;
			return copy;
		}

		ConstReverseIterAdapter& operator-=(difference_type offset) {
			iter_ -= offset;
			return *this;
		}

		ConstReverseIterAdapter operator-(difference_type offset) const {
			auto copy = *this;
			copy -= offset;
			return copy;
		}

		inline difference_type operator-(const ConstReverseIterAdapter& rhs) const {
			return rhs.iter_ - iter_;
		}

		bool operator==(const ConstReverseIterAdapter& other) const { return iter_ == other.iter_; }
		bool operator!=(const ConstReverseIterAdapter& other) const { return !(*this == other); }
		bool operator<(const ConstReverseIterAdapter& other) const { return iter_ < other.iter_; }
		bool operator>(const ConstReverseIterAdapter& other) const { return iter_ > other.iter_; }
		value_type operator*() const { return Converter::convert(*iter_); }

		const TIter& iter() const { return iter_; }

	protected:
		TIter iter_;
	};


	/**
	 * @brief 反向迭代器适配器
	 * @tparam Converter	类型转换器
	 * @tparam TIter		迭代器指向类型
	 */
	template <typename Converter, typename TIter>
	class ReverseIterAdapter : public ConstReverseIterAdapter<Converter, TIter> {
	public:
		using difference_type = typename std::iterator_traits<TIter>::difference_type;
		using value_type = typename Converter::ResultType;
		using pointer = typename Converter::ResultType*;
		using reference = typename Converter::ResultType&;
		using iterator_category = typename std::iterator_traits<TIter>::iterator_category;

		using _BaseType = ConstReverseIterAdapter<Converter, TIter>;

		explicit ReverseIterAdapter() : _BaseType() {}

		explicit ReverseIterAdapter(TIter iter) : _BaseType(iter) {}

		explicit ReverseIterAdapter(_BaseType const_iter) : _BaseType(const_iter) {}

		ReverseIterAdapter& operator++() {
			_BaseType::operator++();
			return *this;
		}

		ReverseIterAdapter& operator--() {
			_BaseType::operator--();
			return *this;
		}

		ReverseIterAdapter operator++(int) {
			auto copy = *this;
			_BaseType::operator++();
			return copy;
		}

		ReverseIterAdapter operator--(int) {
			auto copy = *this;
			_BaseType::operator--();
			return copy;
		}

		ReverseIterAdapter& operator+=(difference_type offset) {
			_BaseType::operator+=(offset);
			return *this;
		}

		ReverseIterAdapter operator+(difference_type offset) const {
			auto copy = *this;
			copy += offset;
			return copy;
		}

		ReverseIterAdapter& operator-=(difference_type offset) {
			_BaseType::operator-=(offset);
			return *this;
		}

		ReverseIterAdapter operator-(difference_type offset) const {
			auto copy = *this;
			copy -= offset;
			return copy;
		}

		value_type operator*() const { return Converter::convert(*this->iter_); }

		inline difference_type operator-(const ReverseIterAdapter& rhs) const {
			return _BaseType::operator-(rhs);
		}
	};
	/// @endcond


	/** 表示连续存储的ObjectRef序列的类 */
	template <typename T>
	class Array : public ObjectRef {
	public:
		using value_type = T;
		using ElementNodeType = std::conditional_t<std::is_base_of_v<ObjectRef, T>, ObjectRef, T>;
		using NodeType = ArrayNode<ElementNodeType>;

		/** 构造函数, 从ObjectPtr<Object>构造 */
		Array(ObjectPtr<Object> n) {
			static_assert(std::is_base_of_v<ObjectRef, T> || std::is_pod_v<T>, "T must inherit from ObjectRef");
			data_ = std::move(n);
		}

		/** 默认构造函数，构造一个空的Array */
		Array() : Array(NodeType::Empty()) {}

		/** 移动构造函数 */
		Array(Array<T>&& other) {					// NOLINT(*)
			data_ = std::move(other.data_);
		}

		/** 复制构造函数 */
		Array(const Array<T>& other) {				// NOLINT(*)
			data_ = other.data_;
		}

		/** 构造函数，从其他类型的Array构造 */
		template <typename U, typename = typename std::enable_if_t<std::is_convertible_v<U, T>>>
		Array(const Array<U>& init) : Array() {		// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/**
		 * @brief 构造函数，从迭代器构造
		 * @param first 开始的迭代器(包含)
		 * @param last	结束的迭代器(不含）
		 * @tparam IterType 迭代器类型
		 */
		template <typename IterType, typename = typename std::enable_if_t<is_iterator_v<IterType>>>
		Array(IterType first, IterType last) : Array() {
			static_assert(is_valid_iterator_v<T, IterType>, "IterType cannot be inserted into a Array<T>");
			assign(first, last);
		}

		/** 构造函数，从初始化列表构造 */
		Array(std::initializer_list<T> init) : Array() {		// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/** 构造函数，从std::vector构造 */
		Array(const std::vector<T>& init) : Array() {			// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/** 构造函数，从其他类型的std::vector构造 */
		template <typename U, typename = typename std::enable_if_t<std::is_convertible_v<U, T>>>
		Array(const std::vector<U>& init) : Array() {			// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/** 构造函数，从std::unordered_set构造 */
		Array(const std::unordered_set<T>& init) : Array() {	// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/** 构造函数，从其他类型的std::unordered_set构造 */
		template <typename U, typename = typename std::enable_if_t<std::is_convertible_v<U, T>>>
		Array(const std::unordered_set<U>& init) : Array() {	// NOLINT(*)
			assign(init.begin(), init.end());
		}

		/**
		 * @brief 构造函数，从初始值构造
		 * @param n		元素数量
		 * @param val	初始值
		 */
		template <typename U, typename = typename std::enable_if_t<std::is_convertible_v<U, T>>>
		explicit Array(const size_t n, const U& val) : Array(NodeType::CreateRepeated(n, val)) {}

		/** 移动赋值函数 */
		Array<T>& operator=(Array<T>&& other) {
			data_ = std::move(other.data_);
			return *this;
		}

		/** 复制赋值函数 */
		Array<T>& operator=(const Array<T>& other) {
			data_ = other.data_;
			return *this;
		}

		/**
		 * @brief 从给定的对象指针获取一个Array实例
		 * @param data 指定的对象指针
		 * @return 获得的Array实例
		 */
		static Array Get(ObjectPtr<Object> n) {
			return Array(n);
		}

		/** 获取一个空的Array实例 */
		static Array Init() {
			return {};
		}

		/** 将Array<T>转为std::vector<T> */
		operator std::vector<T>() const {
			return std::vector<T>(this->begin(), this->end());
		}

		/** 将Array<T>转为std::vector<U>, T可以转换为U */
		template <typename U, typename = typename std::enable_if_t<std::is_convertible_v<T, U>>>
		operator std::vector<U>() const {
			return std::vector<U>(this->begin(), this->end());
		}

		/** 复制一个Array */
		Array<T> clone(int64_t depth = 1) const {
			return Downcast<Array<T>>(ObjectRef::clone(depth));
		}

	public:
		/// @cond
		struct ValueConverter {
			using ResultType = T;
			static T convert(const ElementNodeType& n) {
				if constexpr (std::is_same_v<ElementNodeType, T>) {
					return n;
				}
				else {
					return DowncastNoCheck<T>(n);
				}
			}
		};
		/// @endcond

		using iterator = IterAdapter<ValueConverter, typename NodeType::iterator>;
		using const_iterator = ConstIterAdapter<ValueConverter, typename NodeType::iterator>;
		using reverse_iterator = ReverseIterAdapter<ValueConverter, typename NodeType::iterator>;
		using const_reverse_iterator = ConstReverseIterAdapter<ValueConverter, typename NodeType::iterator>;

		/** 获取开始迭代器 */
		iterator begin() { return iterator(getArrayNode()->begin()); }

		/** 获取开始const迭代器 */
		const_iterator begin() const { return const_iterator(getArrayNode()->begin()); }

		/** 获取结束迭代器 */
		iterator end() { return iterator(getArrayNode()->end()); }

		/** 获取const迭代器 */
		const_iterator end() const { return const_iterator(getArrayNode()->end()); }

		/** 获取反向开始迭代器 */
		reverse_iterator rbegin() {
			return reverse_iterator(getArrayNode()->end() - 1);
		}

		/** 获取const反向开始迭代器 */
		const_reverse_iterator rbegin() const {
			return const_reverse_iterator(getArrayNode()->end() - 1);
		}

		/** 获取反向结束迭代器 */
		reverse_iterator rend() {
			return reverse_iterator(getArrayNode()->begin() - 1);
		}

		/** 获取const反向结束迭代器 */
		const_reverse_iterator rend() const {
			return const_reverse_iterator(getArrayNode()->begin() - 1);
		}

	public:
		/**
		 * @brief 获取指定索引的元素（只读，修改值用set()方法）
		 * @param index 索引（支持负数索引）
		 * @return 索引指定的元素
		 */
		T operator[](int64_t index) const {

			// 检查：下标越界
			ICRAFT_CHECK(-(int64_t)size() <= index && index < (int64_t)size())
				.append("Index {} out of bounds {}", index, size());

			index = index >= 0 ? index : size() + index;

			auto p = getArrayNode();

			// 检查：
			ICRAFT_CHECK(p != nullptr).append("ValueError: cannot index a null array");

			return ValueConverter::convert(*(p->begin() + index));
		}

		/** 获取Array的大小 */
		size_t size() const {
			return getArrayNode() == nullptr ? 0 : getArrayNode()->size();
		}

		/** 获取Array的容量 */
		size_t capacity() const {
			return getArrayNode() == nullptr ? 0 : getArrayNode()->capacity();
		}

		/** 检查Array是否为空 */
		bool empty() const {
			return size() == 0;
		}

		/** 获取Array的第一个元素 */
		T front() const {
			auto p = getArrayNode();

			// 检查：
			ICRAFT_CHECK(p != nullptr).append("ValueError: cannot index a null array");

			// 检查：
			ICRAFT_CHECK_GT(p->size(), 0).append("IndexError: cannot index an empty array");

			return ValueConverter::convert(*(p->begin()));
		}

		/** 获取Array最后一个元素 */
		T back() const {
			auto p = getArrayNode();

			// 检查：
			ICRAFT_CHECK(p != nullptr).append("ValueError: cannot index a null array");

			// 检查：
			ICRAFT_CHECK(p->size() > 0).append("IndexError: cannot index an empty array");

			return ValueConverter::convert(*(p->end() - 1));
		}

	public:
		/**
		 * @brief 向Array末尾添加新元素
		 * @param item 被添加的元素
		 */
		void push_back(const T& item) {
			getArrayNode()->data_.push_back(item);
		}

		/**
		 * @brief 向Array中插入元素
		 * @param position	插入点
		 * @param val		插入的元素
		 */
		void insert(const_iterator position, const T& val) {

			// 检查：
			ICRAFT_CHECK(data_ != nullptr).append("ValueError: cannot insert a null array");

			getArrayNode()->data_.insert(position.iter(), val);
		}

		/**
		 * @brief 向Array中插入元素
		 * @param index		插入点索引（支持负数索引）
		 * @param val		插入的元素
		 */
		void insert(int64_t index, const T& val) {
			auto i = getUIndex(index, true);
			insert(this->begin() + i, val);
		}

		/**
		 * @brief 向Array中插入一系列元素
		 * @param position	插入点
		 * @param first		插入元素的开始迭代器
		 * @param last		插入元素的结束迭代器
		 */
		template <typename IterType>
		void insert(const_iterator position, IterType first, IterType last) {

			static_assert(is_valid_iterator_v<T, IterType>, "IterType cannot be inserted into a Array<T>");

			if (first == last) {
				return;
			}

			// 检查：
			ICRAFT_CHECK(data_ != nullptr).append("ValueError: cannot insert a null array");

			getArrayNode()->data_.insert(position.iter(), first, last);
		}

		/** 从Array中移除最后一个元素 */
		void pop_back() {

			// 检查：
			ICRAFT_CHECK(data_ != nullptr).append("ValueError: cannot pop_back because array is null");

			// 检查：
			ICRAFT_CHECK(getArrayNode()->size() > 0).append("ValueError: cannot pop_back because array is empty");

			getArrayNode()->data_.pop_back();
		}

		/**
		 * @brief 擦除指定位置的元素
		 * @param position 迭代器指定的被擦除的位置
		 */
		iterator erase(const_iterator position) {

			// 检查：
			ICRAFT_CHECK(data_ != nullptr).append("ValueError: cannot erase a null array");

			int64_t st = position - begin();
			int64_t size = getArrayNode()->size();

			// 检查：
			ICRAFT_CHECK(0 <= st && st < size)
				.append("ValueError: cannot erase at index {}, because Array size is {}", st, size);

			return iterator(getArrayNode()->data_.erase(position.iter()));
		}

		/**
		 * @brief 擦除指定位置的元素
		 * @param index 被擦除的位置索引（支持负数索引）
		 */
		uint64_t erase(int64_t index) {
			auto i = getUIndex(index);
			return erase(this->begin() + i) - begin();
		}

		/**
		 * @brief 擦除指定范围的元素
		 * @param first 擦除范围的开始迭代器
		 * @param last	擦除范围的结束迭代器
		 */
		iterator erase(const_iterator first, const_iterator last) {

			if (first == last) {
				return iterator(last);
			}

			// 检查：
			ICRAFT_CHECK(data_ != nullptr).append("ValueError: cannot erase a null array");

			int64_t size = getArrayNode()->size();
			int64_t st = first - begin();
			int64_t ed = last - begin();

			// 检查：
			ICRAFT_CHECK(st < ed).append("ValueError: cannot erase array in range [{},{})", st, ed);

			// 检查：
			ICRAFT_CHECK(0 <= st && st <= size && 0 <= ed && ed <= size)
				.append("ValueError: cannot erase array in range [{},{}), because array size is {}",
				st, ed, size);

			return iterator(getArrayNode()->data_.erase(first.iter(), last.iter()));
		}

		/**
		 * @brief 调整Array大小
		 * @param n 新的大小
		 */
		void resize(int64_t n) {

			ICRAFT_CHECK_GE(n, 0).append("ValueError: cannot resize an Array to negative size");

			if (data_ == nullptr) {
				data_ = NodeType::Empty(capacity());
				return;
			}

			getArrayNode()->data_.resize(n);
		}

		/**
		 * @brief 为Array预留容量
		 * @param n 预留的容量大小
		 */
		void reserve(int64_t n) {

			if (data_ == nullptr) {
				data_ = NodeType::Empty(capacity());
				return;
			}

			getArrayNode()->data_.reserve(n);
		}

		/** 释放所有的元素 */
		void clear() {
			if (data_ != nullptr) {
				getArrayNode()->data_.clear();
			}
		}

	public:
		/**
		 * @brief 设置索引指定的元素
		 * @param index	索引（支持负数索引）
		 * @param value	被设置的元素
		 */
		void set(int64_t index, T value) {

			// 检查：下标越界
			ICRAFT_CHECK(-(int64_t)size() <= index && index < (int64_t)size())
				.append("Index {} out of bounds {}", index, size());

			index = index >= 0 ? index : size() + index;

			getArrayNode()->data_[index] = std::move(value);
		}

		/** 获取底层ArrayNode的裸指针 */
		NodeType* getArrayNode() const { return static_cast<NodeType*>(data_.get()); }

		/**
		 * @brief 对Array做映射
		 * map方法接受一个参数为T返回值为U类型的函数，
		 * 调用该函数对Array中的每一个元素进行映射
		 * @tparam F	映射函数的类型
		 * @tparam		映射函数的返回值类型，也即map返回Array的元素类型
		 * @param fmap	映射函数
		 * @return 返回映射后的Array
		 */
		template <typename F, typename U = std::invoke_result_t<F, T>>
		Array<U> map(F fmap) const {
			return Array<U>::Get(MapHelper(data_, fmap));
		}

		/**
		 * @brief 对Array做过滤
		 * map方法接受一个参数为T返回值为bool类型的过滤函数，
		 * 保留Array中的每一个符合条件的元素
		 * @tparam F		过滤函数的类型
		 * @param ffilter	过滤函数
		 * @return 返回过滤后的Array
		 */
		template <typename F, typename = std::enable_if_t<std::is_same_v<bool, std::invoke_result_t<F, T>>>>
		Array<T> filter(F ffilter) const {

			auto node = getArrayNode();
			auto data = NodeType::CopyFrom(node->size(), node);
			FilterHelper(data, ffilter);

			return Array<T>::Get(std::move(data));
		}

		/**
		 * @brief 对Array做删除
		 * map方法接受一个参数为T返回值为bool类型的删除函数，
		 * 删除Array中的每一个符合条件的元素
		 * @tparam F		删除函数的类型
		 * @param fremove	删除函数
		 * @return 返回删除后的Array
		 */
		template <typename F, typename = std::enable_if_t<std::is_same_v<bool, std::invoke_result_t<F, T>>>>
		void remove(F fremove) {

			auto ffilter = [&fremove](T t) {
				return !fremove(std::move(t));
			};

			FilterHelper(data_, ffilter);
		}

		/**
		 * @brief 检查Array是否包含某个元素
		 * @tparam T	元素的类型
		 * @param value 元素值
		 * @return 如果Array中有元素和value相等，则返回true
		 */
		bool contains(T value) const {
			return std::any_of(begin(), end(), [&](auto i) {return i == value; });
		}

		/**
		 * @brief 检查Array是否精确包含某个元素，即同一个数据
		 * @tparam T	元素的类型
		 * @param value 元素值
		 * @return 如果Array中有元素和value相同，则返回true
		 */
		bool exactContains(T value) const {
			return std::any_of(begin(), end(), [&](auto i) {return i.same_as(value); });
		}

		/** 反向排列Array中的元素 */
		void reverse() {
			auto array_node = getArrayNode();
			std::reverse(array_node->begin(), array_node->end());
		}

		/** 交换Array中的两个元素 */
		void swap(int64_t lhs_index, int64_t rhs_index) {
			auto array_node = getArrayNode();
			std::swap(array_node->data_[getUIndex(lhs_index)], array_node->data_[getUIndex(rhs_index)]);
		}

		/**
		 * @brief 重置Array到迭代器指定的内容
		 * @param first		迭代器开始位置
		 * @param last		迭代器结束位置
		 * @tparam IterType 迭代器类型
		 */
		template <typename IterType>
		void assign(IterType first, IterType last) {
			int64_t cap = std::distance(first, last);

			// 检查：
			ICRAFT_CHECK_GE(cap, 0).append("ValueError: cannot construct an Array of negative size");

			auto p = getArrayNode();
			if (p != nullptr && data_.unique() && p->capacity() >= cap) {
				// do not have to make new space
				p->clear();
			}
			else {
				// create new space
				data_ = NodeType::Empty(cap);
				p = getArrayNode();
			}

			for (auto it = first; it != last; it++) {
				p->data_.push_back(ElementNodeType(T(*it)));
			}
		}

		/**
		 * @brief 拼接另一个Array
		 * @param other 被拼接的Array
		 */
		void concat(const Array<T>& rhs) {
			for (const auto& x : rhs) {
				this->push_back(x);
			}
		}

		/**
		 * @brief 对Array内部元素进行原地排序
		 * @param comp 比较函数
		 */
		void sort(std::function<bool(T, T)> comp) {

			std::sort(getArrayNode()->data_.begin(), getArrayNode()->data_.end(),
				[&](ObjectRef a, ObjectRef b) {
					return comp(Downcast<T>(a), Downcast<T>(b));
				}
			);
		}

	private:
		uint64_t getUIndex(int64_t index, bool insert = false) const {

			auto array_size = this->size();

			if (insert) {
				array_size++;
			}

			// 检查：下标越界
			ICRAFT_CHECK(index >= -(int64_t)array_size && index < (int64_t)array_size)
				.append("index out of range, index = {} vs. size = {}", index, array_size);

			if (index < 0) {
				index = array_size + index;
			}

			return index;
		}

		template <typename F, typename U = std::invoke_result_t<F, T>>
		static ObjectPtr<Object> MapHelper(ObjectPtr<Object> data, F fmap) {

			if (data == nullptr) {
				return nullptr;
			}

			// 检查：
			ICRAFT_CHECK(data->isInstance<NodeType>());

			constexpr bool compatible_types = is_valid_iterator_v<T, U*> || is_valid_iterator_v<U, T*>;

			ObjectPtr<NodeType> output = nullptr;
			auto arr = static_cast<NodeType*>(data.get());

			auto it = arr->begin();

			if constexpr (compatible_types) {
				bool all_identical = true;
				for (; it != arr->end(); it++) {
					U mapped = fmap(ValueConverter::convert(*it));
					if (!mapped.same_as(*it)) {
						all_identical = false;
						output = NodeType::CreateRepeated(arr->size(), U());
						output->initRange(0, arr->begin(), it);
						output->setItem(it - arr->begin(), std::move(mapped));
						it++;
						break;
					}
				}

				if (all_identical) {
					return data;
				}
			}
			else {
				output = NodeType::CreateRepeated(arr->size(), U());
			}

			for (; it != arr->end(); it++) {
				U mapped = fmap(ValueConverter::convert(*it));
				output->setItem(it - arr->begin(), std::move(mapped));
			}

			return output;
		}

		template <typename F, typename = std::enable_if_t<std::is_same_v<bool, std::invoke_result_t<F, T>>>>
		static void FilterHelper(ObjectPtr<Object> data, F ffilter) {

			if (data == nullptr) {
				return;
			}

			// 检查：
			ICRAFT_CHECK(data->isInstance<NodeType>());

			auto arr = static_cast<NodeType*>(data.get());
			auto arr_size = arr->size();
			auto keep_map = std::vector<bool>(arr_size, false);
			size_t keep_num = 0;

			for (auto it = arr->begin(); it != arr->end(); it++) {
				auto keep = ffilter(ValueConverter::convert(*it));
				if (keep) {
					keep_map[it - arr->begin()] = true;
					keep_num++;
				}
			}

			if (keep_num == arr_size) {
				return;
			}

			size_t keep_count = 0;
			for (auto i = 0; i < keep_map.size(); i++) {

				if (keep_map[i]) {

					if (keep_count != i) {
						arr->setItem(keep_count, std::move(arr->at(i)));
					}

					keep_count++;
				}
			}

			arr->shrinkBy(arr_size - keep_num);

			return;
		}
	};
}

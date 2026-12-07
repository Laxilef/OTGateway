const setupForm = (formSelector, onResultCallback = null, noCastItems = []) => {
  const form = document.querySelector(formSelector);
  if (!form) {
    return;
  }

  form.querySelectorAll('input').forEach(item => {
    item.addEventListener('change', (event) => {
      if (!event.target.checkValidity()) {
        event.target.setAttribute('aria-invalid', true);

      } else if (event.target.hasAttribute('aria-invalid')) {
        event.target.removeAttribute('aria-invalid');
      }
    })
  });

  form.addEventListener('submit', async (event) => {
    event.preventDefault();

    const url = form.action;
    let button = form.querySelector('button[type="submit"]');
    let defaultText;

    if (button) {
      defaultText = button.textContent;
      button.textContent = i18n("button.wait");
      button.setAttribute('disabled', true);
      button.setAttribute('aria-busy', true);
    }

    const onSuccess = (result) => {
      if (button) {
        button.textContent = i18n('button.saved');
        button.classList.add('success');
        button.removeAttribute('aria-busy');

        setTimeout(() => {
          button.removeAttribute('disabled');
          button.classList.remove('success', 'failed');
          button.textContent = defaultText;
        }, 5000);
      }
    };

    const onFailed = () => {
      if (button) {
        button.textContent = i18n('button.error');
        button.classList.add('failed');
        button.removeAttribute('aria-busy');

        setTimeout(() => {
          button.removeAttribute('disabled');
          button.classList.remove('success', 'failed');
          button.textContent = defaultText;
        }, 5000);
      }
    };

    try {
      let fd = new FormData(form);
      let checkboxes = form.querySelectorAll('input[type="checkbox"]');
      for (let checkbox of checkboxes) {
        fd.append(checkbox.getAttribute('name'), checkbox.checked);
      }

      let response = await fetch(url, {
        method: "POST",
        cache: "no-cache",
        credentials: "include",
        headers: {
          "Content-Type": "application/json"
        },
        body: form2json(fd, noCastItems)
      });

      if (!response.ok) {
        throw new Error('Response not valid');
      }

      const result = response.status != 204 ? (await response.json()) : null;
      onSuccess(result);

      if (onResultCallback instanceof Function) {
        onResultCallback(result);
      }

    } catch (err) {
      console.log(err);
      onFailed();
    }
  });
}

const setBusy = (busySelector, contentSelector, value, parent = undefined) => {
  if (!value) {
    hide(busySelector, parent);
    show(contentSelector, parent);

  } else {
    show(busySelector, parent);
    hide(contentSelector, parent);
  }
}

const setAriaState = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let item = parent.querySelector(selector);
  if (!item) {
    return;
  }

  item.setAttribute('aria-invalid', !value);
}

const setStatus = (selector, state, color = undefined, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let item = parent.querySelector(selector);
  if (!item) {
    return;
  }

  [...item.classList].forEach(cName => {
    if (cName.indexOf("icons-") === 0) {
      item.classList.remove(cName);
    }
  });

  item.classList.add(`icons-${state}`);
  
  if (color !== undefined) {
    item.classList.add(`icons-color-${color}`);
  }
}

const setState = (selector, state, parent = undefined) => {
  return setStatus(
    selector,
    state ? "success" : "error",
    state ? "green" : "gray",
    parent
  );
}

const setValue = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    item.innerHTML = value;
  }
}

const setTextValue = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    item.textContent = value;
  }
}

const appendValue = (selector, value, nl = null, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    if (item.innerHTML.trim().length > 0) {
      if (nl !== null) {
        item.innerHTML += nl;
      }

      item.innerHTML += value;

    } else {
      item.innerHTML = value;
    }
  }
}

const setCheckboxValue = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let item = parent.querySelector(selector);
  if (!item) {
    return;
  }

  item.checked = value;

  setTimeout(() => {
    item.dispatchEvent(new Event("change"));
  }, 10);
}

const setRadioValue = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    const checked = item.value == value;
    if (item.checked != checked) {
      item.checked = checked;

      setTimeout(() => {
        item.dispatchEvent(new Event("change"));
      }, 10);
    }
  }
}

const setInputValue = (selector, value, attrs = {}, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    if (attrs instanceof Object) {
      for (let attrKey of Object.keys(attrs)) {
        item.setAttribute(attrKey, attrs[attrKey]);
      }
    }

    item.value = value;

    setTimeout(() => {
      item.dispatchEvent(new Event("change"));
    }, 10);
  }
}

const setSelectValue = (selector, value, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }
  
  let item = parent.querySelector(selector);
  if (!item) {
    return;
  }

  for (let option of item.options) {
    option.selected = option.value == value;
  }
}

const show = (selector, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    if (item.classList.contains('hidden')) {
      item.classList.remove('hidden');
    }
  }
}

const hide = (selector, parent = undefined) => {
  if (parent === undefined) {
    parent = document;
  }

  let items = parent.querySelectorAll(selector);
  if (!items.length) {
    return;
  }

  for (let item of items) {
    if (!item.classList.contains('hidden')) {
      item.classList.add('hidden');
    }
  }
}

function unit2str(unitSystem, units = {}, defaultValue = '?') {
  return (unitSystem in units) 
    ? units[unitSystem] 
    : defaultValue;
}

const temperatureUnit = (unitSystem) => {
  return unit2str(unitSystem, {
    0: "°C",
    1: "°F"
  });
}

const pressureUnit = (unitSystem) => {
  return unit2str(unitSystem, {
    0: "bar",
    1: "psi"
  });
}

const volumeUnit = (unitSystem) => {
  return unit2str(unitSystem, {
    0: i18n('units.liter'),
    1: i18n('units.gallon')
  });
}

const purposeUnit = (purpose, unitSystem) => {
  const tUnit = temperatureUnit(unitSystem);

  return unit2str(purpose, {
    0:    tUnit,
    1:    tUnit,
    2:    tUnit,
    3:    tUnit,
    4:    tUnit,
    5:    tUnit,
    6:    `${volumeUnit(unitSystem)}/${i18n('units.min')}`,
    7:    tUnit,
    8:    "%",
    248:  "%",
    249:  i18n('units.kw'),
    250:  i18n('units.rpm'),
    251:  i18n('units.ppm'),
    252:  pressureUnit(unitSystem),
    253:  "%",
    254:  tUnit
  }, null);
}

const memberIdToVendor = (memberId) => {
  // https://github.com/Jeroen88/EasyOpenTherm/blob/main/src/EasyOpenTherm.h
  // https://github.com/Evgen2/SmartTherm/blob/v0.7/src/Web.cpp
  const vendorList = {
    1:    "Baxi",
    2:    "AWB/Brink/Viessmann",
    4:    "ATAG/Baxi/Brötje/ELCO/GEMINOX",
    5:    "Itho Daalderop",
    6:    "IDEAL",
    8:    "Buderus/Bosch/Hoval",
    9:    "Ferroli",
    11:   "Remeha/De Dietrich",
    16:   "Unical",
    24:   "Vaillant/Bulex",
    27:   "Baxi",
    29:   "Itho Daalderop",
    33:   "Viessmann",
    41:   "Italtherm/Radiant",
    56:   "Baxi",
    131:  "Nefit",
    148:  "Navien",
    173:  "Intergas",
    247:  "Baxi Ampera",
    248:  "Zota Lux-X"
  };
  
  return (memberId in vendorList) 
    ? vendorList[memberId] 
    : "unknown vendor";
}

function form2json(data, noCastItems = []) {
  let method = function (object, pair) {
    let keys = pair[0].replace(/\]/g, '').split('[');
    let key = keys[0];
    let value = pair[1];

    if (!noCastItems.includes(keys.join('.'))) {
      if (value === 'true' || value === 'false') {
        value = value === 'true';

      } else if (typeof (value) === 'string' && value.trim() !== '' && !isNaN(value)) {
        value = parseFloat(value);
      }
    }

    if (keys.length > 1) {
      let i, x, segment;
      let last = value;
      let type = isNaN(keys[1]) ? {} : [];
      value = segment = object[key] || type;

      for (i = 1; i < keys.length; i++) {
        x = keys[i];
        if (i == keys.length - 1) {
          if (Array.isArray(segment)) {
            segment.push(last);
          } else {
            segment[x] = last;
          }
        } else if (segment[x] == undefined) {
          segment[x] = isNaN(keys[i + 1]) ? {} : [];
        }
        segment = segment[x];
      }
    }

    object[key] = value;
    return object;
  }

  let object = Array.from(data).reduce(method, {});
  return JSON.stringify(object);
}

function dec2hex(i) {
  let hex = parseInt(i).toString(16);
  if (hex.length % 2 != 0) {
    hex = `0${hex}`;
  }
  
  return hex.toUpperCase();
}

function constrain(amt, low, high) {
  return ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)));
}

function c2f(value) {
  return (9 / 5) * value + 32;
}

function f2c(value) {
  return (value - 32) * (5 / 9);
}
